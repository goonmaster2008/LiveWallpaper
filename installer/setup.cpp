// =============================================================================
// Live Wallpaper Engine - self-contained installer / uninstaller
//
// Target only: Windows 10 Enterprise LTSC 2019, build 17763, x64.
// The payload (engine, wallpaper, demo clip) is appended to this executable by
// tools\pack.ps1. Nothing else is required on the target machine.
//
// Build:  installer\build_installer.bat
// =============================================================================
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <objbase.h>
#include <wchar.h>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <utility>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Dialog resource ids (must match setup.rc)
// ---------------------------------------------------------------------------
#define IDD_SETUP          100
#define IDC_TITLE          101
#define IDC_SUBTITLE       102
#define IDC_PAGE_TEXT      103
#define IDC_OS_INFO        104
#define IDC_PATH_LABEL     105
#define IDC_PATH_EDIT      106
#define IDC_BROWSE         107
#define IDC_CHK_AUTOSTART  108
#define IDC_CHK_CONTEXT    109
#define IDC_CHK_START      110
#define IDC_STATUS         111
#define IDC_PROGRESS       112
#define IDC_BACK           113
#define IDC_NEXT           114
#define IDC_CANCEL         115

#define WM_INSTALL_PROGRESS (WM_APP + 1)
#define WM_INSTALL_DONE     (WM_APP + 2)

// ---------------------------------------------------------------------------
// Appended payload format (see tools\pack.ps1)
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct PackFooter {
    char     magic[8];          // "LWPACK01"
    uint32_t version;           // 1
    uint32_t count;             // number of files
    uint64_t payloadOffset;     // absolute offset in this exe
    uint64_t payloadSize;       // bytes of payload
    uint32_t reserved1;
    unsigned char reserved[28];
};
struct PackEntryHeader {
    uint32_t nameLen;           // bytes, UTF-8
    uint32_t dataLen;
    uint32_t flags;
    uint32_t reserved;
};
#pragma pack(pop)

struct PayloadFile {
    std::wstring name;
    std::vector<unsigned char> data;
};

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
static HINSTANCE g_inst = nullptr;
static bool g_supported = false;
static std::wstring g_osLabel;
static std::wstring g_setupLog;
static volatile bool g_cancel = false;

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static void SetupLog(const wchar_t *fmt, ...)
{
    if (g_setupLog.empty()) return;
    FILE *f = _wfopen(g_setupLog.c_str(), L"a");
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

static std::wstring WinError(DWORD err)
{
    wchar_t buf[256] = {0};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, buf, ARRAYSIZE(buf), nullptr);
    std::wstring s = buf;
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n')) s.pop_back();
    return s;
}

// ---------------------------------------------------------------------------
// Paths / helpers
// ---------------------------------------------------------------------------
static std::wstring SelfPath()
{
    wchar_t buf[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, buf, ARRAYSIZE(buf));
    return buf;
}

static std::wstring DirOf(const std::wstring &path)
{
    size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? std::wstring() : path.substr(0, p);
}

static bool EnsureDir(const std::wstring &dir)
{
    if (dir.empty()) return false;
    std::wstring cur;
    size_t i = 0;
    if (dir.size() >= 2 && dir[1] == L':') { cur = dir.substr(0, 2); i = 2; }
    for (; i < dir.size(); ++i) {
        if (dir[i] == L'\\' || dir[i] == L'/') {
            if (!cur.empty() && cur.back() != L'\\') cur += L'\\';
            if (GetFileAttributesW(cur.c_str()) == INVALID_FILE_ATTRIBUTES)
                CreateDirectoryW(cur.c_str(), nullptr);
        } else {
            cur += dir[i];
        }
    }
    if (!cur.empty() && GetFileAttributesW(cur.c_str()) == INVALID_FILE_ATTRIBUTES)
        CreateDirectoryW(cur.c_str(), nullptr);
    return GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static std::wstring Utf8ToWide(const char *s, DWORD len)
{
    if (len == 0) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s, (int)len, nullptr, 0);
    std::wstring out;
    if (n > 0) { out.resize(n); MultiByteToWideChar(CP_UTF8, 0, s, (int)len, &out[0], n); }
    return out;
}

static bool ReadExact(HANDLE h, void *dst, DWORD n)
{
    BYTE *p = (BYTE *)dst;
    DWORD done = 0;
    while (done < n) {
        DWORD got = 0;
        if (!ReadFile(h, p + done, n - done, &got, nullptr) || got == 0) return false;
        done += got;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Read the embedded payload
// ---------------------------------------------------------------------------
static bool ReadPayload(std::vector<PayloadFile> &files, std::wstring &err)
{
    std::wstring self = SelfPath();
    HANDLE h = CreateFileW(self.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = L"Setup cannot open itself: " + WinError(GetLastError());
        return false;
    }

    LARGE_INTEGER fsize;
    if (!GetFileSizeEx(h, &fsize) || fsize.QuadPart < (LONGLONG)sizeof(PackFooter)) {
        err = L"Setup file is too small / has no embedded payload.";
        CloseHandle(h); return false;
    }

    LARGE_INTEGER pos;
    pos.QuadPart = fsize.QuadPart - (LONGLONG)sizeof(PackFooter);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        err = L"Cannot seek to payload footer: " + WinError(GetLastError());
        CloseHandle(h); return false;
    }

    PackFooter footer;
    ZeroMemory(&footer, sizeof(footer));
    if (!ReadExact(h, &footer, sizeof(footer))) {
        err = L"Cannot read payload footer.";
        CloseHandle(h); return false;
    }

    if (memcmp(footer.magic, "LWPACK01", 8) != 0 || footer.version != 1) {
        err = L"No valid LiveWallpaper payload found in setup file.";
        CloseHandle(h); return false;
    }
    if (footer.payloadOffset > (uint64_t)fsize.QuadPart ||
        footer.payloadSize > (uint64_t)fsize.QuadPart - footer.payloadOffset) {
        err = L"Corrupt payload size in setup file.";
        CloseHandle(h); return false;
    }
    if (footer.count == 0 || footer.count > 512) {
        err = L"Corrupt payload file count.";
        CloseHandle(h); return false;
    }

    pos.QuadPart = (LONGLONG)footer.payloadOffset;
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        err = L"Cannot seek to payload data.";
        CloseHandle(h); return false;
    }

    files.clear();
    for (uint32_t i = 0; i < footer.count; ++i) {
        PackEntryHeader eh;
        if (!ReadExact(h, &eh, sizeof(eh))) { err = L"Truncated payload."; CloseHandle(h); return false; }
        if (eh.nameLen == 0 || eh.nameLen > 4096 || eh.dataLen > 256u * 1024u * 1024u) {
            err = L"Invalid payload entry."; CloseHandle(h); return false;
        }
        std::vector<char> nb(eh.nameLen);
        if (!ReadExact(h, nb.data(), eh.nameLen)) { err = L"Truncated payload name."; CloseHandle(h); return false; }

        PayloadFile pf;
        pf.name = Utf8ToWide(nb.data(), eh.nameLen);
        pf.data.resize(eh.dataLen);
        if (eh.dataLen && !ReadExact(h, pf.data.data(), eh.dataLen)) {
            err = L"Truncated payload data for " + pf.name + L".";
            CloseHandle(h); return false;
        }
        files.push_back(std::move(pf));
    }

    CloseHandle(h);
    SetupLog(L"Payload read OK: %u files, %llu bytes", footer.count,
             (unsigned long long)footer.payloadSize);
    return true;
}

// Fallback for SFX distribution: the payload files sit in a "payload" folder
// next to this executable instead of being appended to the file.
static bool ReadPayloadFromDir(std::vector<PayloadFile> &files, std::wstring &err)
{
    std::wstring dir = DirOf(SelfPath()) + L"\\payload";
    if (GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
        err = L"No payload folder found next to setup.";
        return false;
    }

    files.clear();
    std::vector<std::wstring> pending;
    pending.push_back(dir);
    while (!pending.empty()) {
        std::wstring cur = pending.back();
        pending.pop_back();
        std::wstring pattern = cur + L"\\*";
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            std::wstring full = cur + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                pending.push_back(full);
                continue;
            }
            std::wstring rel = full.substr(dir.size() + 1);
            std::replace(rel.begin(), rel.end(), L'/', L'\\');

            HANDLE fh = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh == INVALID_HANDLE_VALUE) { err = L"Cannot open payload file " + rel; FindClose(h); return false; }
            LARGE_INTEGER sz;
            if (!GetFileSizeEx(fh, &sz) || sz.QuadPart > 256LL * 1024LL * 1024LL) {
                err = L"Invalid payload file size: " + rel; CloseHandle(fh); FindClose(h); return false;
            }
            PayloadFile pf;
            pf.name = rel;
            pf.data.resize((size_t)sz.QuadPart);
            DWORD got = 0;
            bool ok = (sz.QuadPart == 0) ||
                      ReadFile(fh, pf.data.data(), (DWORD)sz.QuadPart, &got, nullptr) && got == sz.QuadPart;
            CloseHandle(fh);
            if (!ok) { err = L"Cannot read payload file " + rel; FindClose(h); return false; }
            files.push_back(std::move(pf));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    if (files.empty()) { err = L"Payload folder is empty."; return false; }
    SetupLog(L"Payload read from folder: %u files", (unsigned)files.size());
    return true;
}

static bool LoadPayload(std::vector<PayloadFile> &files, std::wstring &err)
{
    std::wstring appendedErr;
    if (ReadPayload(files, appendedErr)) return true;
    if (ReadPayloadFromDir(files, err)) return true;
    err = appendedErr + L" / " + err;
    return false;
}

// ---------------------------------------------------------------------------
// OS version gate
// ---------------------------------------------------------------------------
static std::wstring RegString(HKEY root, const wchar_t *key, const wchar_t *name)
{
    wchar_t buf[512] = {0};
    DWORD n = sizeof(buf);
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, buf, &n) != ERROR_SUCCESS)
        return std::wstring();
    return buf;
}

static void DetectOs()
{
    const wchar_t *cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring product  = RegString(HKEY_LOCAL_MACHINE, cv, L"ProductName");
    std::wstring edition  = RegString(HKEY_LOCAL_MACHINE, cv, L"EditionID");
    std::wstring buildStr = RegString(HKEY_LOCAL_MACHINE, cv, L"CurrentBuild");
    std::wstring dispVer  = RegString(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion");
    DWORD build = wcstoul(buildStr.c_str(), nullptr, 10);

    SYSTEM_INFO si; ZeroMemory(&si, sizeof(si));
    GetNativeSystemInfo(&si);
    bool x64 = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64;

    DWORD ubr = 0;
    DWORD n = sizeof(ubr);
    RegGetValueW(HKEY_LOCAL_MACHINE, cv, L"UBR", RRF_RT_REG_DWORD, nullptr, &ubr, &n);

    g_supported = (build == 17763 && x64);
    wchar_t buf[512];
    swprintf(buf, ARRAYSIZE(buf),
             L"%ls %ls (%ls), Build %lu.%lu, %ls",
             product.empty() ? L"Windows" : product.c_str(),
             edition.empty() ? L"" : edition.c_str(),
             dispVer.empty() ? L"" : dispVer.c_str(),
             build, ubr, x64 ? L"x64" : L"x86/other");
    g_osLabel = buf;
    SetupLog(L"Detected OS: %ls (supported=%d)", g_osLabel.c_str(), g_supported ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Install helpers
// ---------------------------------------------------------------------------
typedef void (__stdcall *ProgressFn)(int pct, const wchar_t *text, void *user);

static void Progress(ProgressFn cb, void *user, int pct, const wchar_t *text)
{
    if (cb) cb(pct, text, user);
    SetupLog(L"[%3d%%] %ls", pct, text);
}

struct Options {
    std::wstring installDir;
    bool autostart = true;
    bool contextMenu = true;
    bool startNow = true;
};

static bool WriteEntry(const std::wstring &installDir, const PayloadFile &pf)
{
    std::wstring rel = pf.name;
    std::replace(rel.begin(), rel.end(), L'/', L'\\');
    std::wstring full = installDir + L"\\" + rel;
    size_t slash = rel.find_last_of(L'\\');
    if (slash != std::wstring::npos)
        if (!EnsureDir(installDir + L"\\" + rel.substr(0, slash))) return false;

    HANDLE h = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        SetupLog(L"Write failed %ls: %ls", full.c_str(), WinError(GetLastError()).c_str());
        return false;
    }
    bool ok = true;
    if (!pf.data.empty()) {
        DWORD written = 0;
        ok = WriteFile(h, pf.data.data(), (DWORD)pf.data.size(), &written, nullptr) &&
             written == pf.data.size();
    }
    CloseHandle(h);
    return ok;
}

static void WriteInstallConfig(const std::wstring &installDir)
{
    std::wstring ini = installDir + L"\\config.ini";
    std::wstring video = installDir + L"\\wallpaper.mp4";
    WritePrivateProfileStringW(L"wallpaper", L"video", video.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"mode", L"fit", ini.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"mute", L"1", ini.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"volume", L"100", ini.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"loop", L"1", ini.c_str());
    WritePrivateProfileStringW(L"wallpaper", L"library", installDir.c_str(), ini.c_str());
    SetupLog(L"config.ini written (video=%ls)", video.c_str());
}

static void RegisterAutostart(const Options &opt)
{
    const wchar_t *run = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, run, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    if (opt.autostart) {
        std::wstring cmd = L"\"" + opt.installDir + L"\\LiveWallpaper.exe\"";
        RegSetValueExW(key, L"LiveWallpaper", 0, REG_SZ,
                       (const BYTE *)cmd.c_str(),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, L"LiveWallpaper");
    }
    RegCloseKey(key);
}

static void RegisterContextMenu(const Options &opt)
{
    const wchar_t *exts[] = { L".mp4", L".mkv", L".avi", L".wmv", L".webm" };
    std::wstring exe = opt.installDir + L"\\LiveWallpaper.exe";
    const wchar_t *label = L"Set as Live Wallpaper";
    for (const wchar_t *ext : exts) {
        std::wstring base = std::wstring(L"Software\\Classes\\") + ext + L"\\shell\\LiveWallpaper";
        if (opt.contextMenu) {
            std::wstring icon = L"\"" + exe + L",0\"";
            std::wstring cmd  = L"\"" + exe + L"\" \"%1\"";
            HKEY k = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, base.c_str(), 0, nullptr, 0,
                                KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(k, nullptr, 0, REG_SZ, (const BYTE *)label,
                               (DWORD)((wcslen(label) + 1) * sizeof(wchar_t)));
                RegSetValueExW(k, L"Icon", 0, REG_SZ, (const BYTE *)icon.c_str(),
                               (DWORD)((icon.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(k);
            }
            std::wstring cmdKey = base + L"\\command";
            k = nullptr;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, cmdKey.c_str(), 0, nullptr, 0,
                                KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(k, nullptr, 0, REG_SZ, (const BYTE *)cmd.c_str(),
                               (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(k);
            }
        } else {
            RegDeleteKeyW(HKEY_CURRENT_USER, (base + L"\\command").c_str());
            RegDeleteKeyW(HKEY_CURRENT_USER, base.c_str());
        }
    }
}

static void RegisterUninstall(const Options &opt)
{
    const wchar_t *key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\LiveWallpaper";
    HKEY k = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    std::wstring setupCopy = opt.installDir + L"\\LiveWallpaper_Setup.exe";
    std::wstring uninst = L"\"" + setupCopy + L"\" /U /D=\"" + opt.installDir + L"\"";
    auto set = [&](const wchar_t *n, const std::wstring &v) {
        RegSetValueExW(k, n, 0, REG_SZ, (const BYTE *)v.c_str(),
                       (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    };
    set(L"DisplayName", L"Live Wallpaper Engine");
    set(L"DisplayVersion", L"1.0.0");
    set(L"Publisher", L"OpenCode");
    set(L"DisplayIcon", opt.installDir + L"\\LiveWallpaper.exe");
    set(L"UninstallString", uninst);
    DWORD one = 1;
    RegSetValueExW(k, L"NoModify", 0, REG_DWORD, (const BYTE *)&one, sizeof(one));
    RegSetValueExW(k, L"NoRepair", 0, REG_DWORD, (const BYTE *)&one, sizeof(one));
    RegCloseKey(k);
}

static bool MakeShortcut(const std::wstring &link, const std::wstring &target,
                         const std::wstring &args, const std::wstring &desc)
{
    IShellLinkW *sl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IShellLinkW, (void **)&sl);
    if (FAILED(hr)) return false;
    sl->SetPath(target.c_str());
    sl->SetArguments(args.c_str());
    sl->SetWorkingDirectory(DirOf(target).c_str());
    sl->SetDescription(desc.c_str());
    IPersistFile *pf = nullptr;
    hr = sl->QueryInterface(IID_IPersistFile, (void **)&pf);
    if (SUCCEEDED(hr)) {
        hr = pf->Save(link.c_str(), TRUE);
        pf->Release();
    }
    sl->Release();
    return SUCCEEDED(hr);
}

// ---------------------------------------------------------------------------
// Main install routine (also runs on a worker thread in GUI mode)
// ---------------------------------------------------------------------------
static bool Install(const Options &opt, ProgressFn cb, void *user)
{
    std::vector<PayloadFile> files;
    std::wstring err;
    if (!LoadPayload(files, err)) { Progress(cb, user, 0, err.c_str()); return false; }

    Progress(cb, user, 3, L"Creating installation folder...");
    if (!EnsureDir(opt.installDir)) {
        Progress(cb, user, 0, L"ERROR: cannot create installation folder.");
        return false;
    }
    if (g_cancel) return false;

    int step = 0;
    for (const PayloadFile &pf : files) {
        if (g_cancel) return false;
        int pct = 5 + (int)((++step * 60) / (int)files.size());
        std::wstring msg = L"Extracting " + pf.name + L"...";
        Progress(cb, user, pct, msg.c_str());
        if (!WriteEntry(opt.installDir, pf)) {
            Progress(cb, user, 0, (L"ERROR: cannot write " + pf.name).c_str());
            return false;
        }
    }

    Progress(cb, user, 68, L"Copying uninstaller...");
    std::wstring self = SelfPath();
    std::wstring setupCopy = opt.installDir + L"\\LiveWallpaper_Setup.exe";
    if (_wcsicmp(self.c_str(), setupCopy.c_str()) != 0)
        CopyFileW(self.c_str(), setupCopy.c_str(), FALSE);

    Progress(cb, user, 74, L"Writing configuration...");
    WriteInstallConfig(opt.installDir);

    Progress(cb, user, 80, L"Registering autostart and context menu...");
    RegisterAutostart(opt);
    RegisterContextMenu(opt);
    RegisterUninstall(opt);

    Progress(cb, user, 88, L"Creating Start Menu shortcuts...");
    wchar_t progPath[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROGRAMS, nullptr,
                                   SHGFP_TYPE_CURRENT, progPath))) {
        std::wstring exe = opt.installDir + L"\\LiveWallpaper.exe";
        MakeShortcut(std::wstring(progPath) + L"\\Live Wallpaper.lnk", exe, L"",
                     L"Live Wallpaper Engine");
        MakeShortcut(std::wstring(progPath) + L"\\Uninstall Live Wallpaper.lnk",
                     setupCopy, (L"/U /D=\"" + opt.installDir + L"\""),
                     L"Uninstall Live Wallpaper Engine");
    }

    if (opt.startNow) {
        Progress(cb, user, 95, L"Starting Live Wallpaper...");
        std::wstring exe = opt.installDir + L"\\LiveWallpaper.exe";
        STARTUPINFOW si; ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
        PROCESS_INFORMATION pi; ZeroMemory(&pi, sizeof(pi));
        std::wstring cmd = L"\"" + exe + L"\"";
        if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE,
                           CREATE_NO_WINDOW, nullptr, opt.installDir.c_str(),
                           &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        } else {
            SetupLog(L"Start failed: %ls", WinError(GetLastError()).c_str());
        }
    }

    Progress(cb, user, 100, L"Installation complete.");
    return true;
}

// ---------------------------------------------------------------------------
// Uninstall
// ---------------------------------------------------------------------------
static void DeleteTree(const std::wstring &dir)
{
    std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) DeleteTree(full);
        else DeleteFileW(full.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static bool Uninstall(const std::wstring &installDir)
{
    SetupLog(L"Uninstalling from %ls", installDir.c_str());

    STARTUPINFOW si; ZeroMemory(&si, sizeof(si)); si.cb = sizeof(si);
    PROCESS_INFORMATION pi; ZeroMemory(&pi, sizeof(pi));
    wchar_t killCmd[] = L"taskkill /IM LiveWallpaper.exe /F";
    if (CreateProcessW(nullptr, killCmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }

    {
        HKEY runKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                          0, KEY_SET_VALUE, &runKey) == ERROR_SUCCESS) {
            RegDeleteValueW(runKey, L"LiveWallpaper");
            RegCloseKey(runKey);
        }
    }
    const wchar_t *exts[] = { L".mp4", L".mkv", L".avi", L".wmv", L".webm" };
    for (const wchar_t *ext : exts) {
        std::wstring base = std::wstring(L"Software\\Classes\\") + ext + L"\\shell\\LiveWallpaper";
        RegDeleteKeyW(HKEY_CURRENT_USER, (base + L"\\command").c_str());
        RegDeleteKeyW(HKEY_CURRENT_USER, base.c_str());
    }
    RegDeleteKeyW(HKEY_CURRENT_USER,
                  L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\LiveWallpaper");

    wchar_t prog[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROGRAMS, nullptr,
                                   SHGFP_TYPE_CURRENT, prog))) {
        DeleteFileW((std::wstring(prog) + L"\\Live Wallpaper.lnk").c_str());
        DeleteFileW((std::wstring(prog) + L"\\Uninstall Live Wallpaper.lnk").c_str());
    }

    if (!installDir.empty()) DeleteTree(installDir);
    RemoveDirectoryW(installDir.c_str());

    // A running executable cannot delete itself; remove it at next reboot.
    std::wstring self = SelfPath();
    MoveFileExW(self.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
    SetupLog(L"Uninstall finished");
    return true;
}

// ---------------------------------------------------------------------------
// GUI
// ---------------------------------------------------------------------------
enum Page { PG_WELCOME = 0, PG_OPTIONS, PG_PROGRESS, PG_FINISH };
static Page g_page = PG_WELCOME;
static Options g_opt;
static bool g_installOk = false;

static void ShowIds(HWND dlg, const int *ids, bool show)
{
    for (int i = 0; ids[i]; ++i) ShowWindow(GetDlgItem(dlg, ids[i]), show ? SW_SHOW : SW_HIDE);
}

static void SetPage(HWND dlg, Page page)
{
    g_page = page;
    const int welcomeIds[]  = { IDC_TITLE, IDC_SUBTITLE, IDC_PAGE_TEXT, IDC_OS_INFO, 0 };
    const int optionsIds[]  = { IDC_PATH_LABEL, IDC_PATH_EDIT, IDC_BROWSE,
                                IDC_CHK_AUTOSTART, IDC_CHK_CONTEXT, IDC_CHK_START, 0 };
    const int progressIds[] = { IDC_STATUS, IDC_PROGRESS, 0 };
    ShowIds(dlg, welcomeIds,  page == PG_WELCOME || page == PG_FINISH);
    ShowIds(dlg, optionsIds,  page == PG_OPTIONS);
    ShowIds(dlg, progressIds, page == PG_PROGRESS || page == PG_FINISH);

    if (page == PG_WELCOME) {
        SetDlgItemTextW(dlg, IDC_TITLE, L"Live Wallpaper Engine");
        SetDlgItemTextW(dlg, IDC_SUBTITLE,
                        L"Setup f\374r Windows 10 Enterprise LTSC 2019 (Build 17763, x64)");
        SetDlgItemTextW(dlg, IDC_PAGE_TEXT,
            L"Willkommen beim Setup der Live Wallpaper Engine.\n\n"
            L"Dieses Programm installiert den Engine, eine Beispiel-Wallpaper und "
            L"alle ben\366tigten Komponenten in Ihrem Benutzerprofil. "
            L"Es wird beim Anmelden automatisch gestartet und l\344sst sich "
            L"jederzeit \374ber das Tray-Symbol oder die Systemsteuerung "
            L"deinstallieren.\n\n"
            L"Klicken Sie auf 'Weiter', um fortzufahren.");
        SetDlgItemTextW(dlg, IDC_OS_INFO, (L"Erkanntes System: " + g_osLabel).c_str());
        SetDlgItemTextW(dlg, IDC_NEXT, L"Weiter >");
        SetDlgItemTextW(dlg, IDC_BACK, L"Zur\374ck");
        EnableWindow(GetDlgItem(dlg, IDC_BACK), FALSE);
    } else if (page == PG_OPTIONS) {
        SetDlgItemTextW(dlg, IDC_NEXT, L"Installieren");
        EnableWindow(GetDlgItem(dlg, IDC_BACK), TRUE);
    } else if (page == PG_PROGRESS) {
        SetDlgItemTextW(dlg, IDC_STATUS, L"Vorbereitung...");
        SendMessageW(GetDlgItem(dlg, IDC_PROGRESS), PBM_SETPOS, 0, 0);
        EnableWindow(GetDlgItem(dlg, IDC_BACK), FALSE);
        EnableWindow(GetDlgItem(dlg, IDC_NEXT), FALSE);
    } else if (page == PG_FINISH) {
        SetDlgItemTextW(dlg, IDC_TITLE,
                        g_installOk ? L"Installation abgeschlossen" : L"Installation fehlgeschlagen");
        SetDlgItemTextW(dlg, IDC_SUBTITLE, L"");
        SetDlgItemTextW(dlg, IDC_PAGE_TEXT,
            g_installOk
              ? L"Die Live Wallpaper Engine wurde erfolgreich installiert und gestartet.\n\n"
                L"Das Video liegt hinter den Desktop-Symbolen. \326ffnen Sie das "
                L"Tray-Symbol, um ein anderes Video, den Fit-Modus oder den "
                L"Autostart zu \344ndern.\n\n"
                L"Deinstallation: 'Uninstall Live Wallpaper' im Startmen\374 "
                L"oder die Systemsteuerung."
              : L"Die Installation konnte nicht abgeschlossen werden. "
                L"Details stehen in LiveWallpaper_Setup.log im Temp-Verzeichnis.");
        SetDlgItemTextW(dlg, IDC_NEXT, L"Fertig");
        EnableWindow(GetDlgItem(dlg, IDC_NEXT), TRUE);
    }
    InvalidateRect(dlg, nullptr, TRUE);
}

static void __stdcall GuiProgress(int pct, const wchar_t *text, void *user)
{
    HWND dlg = (HWND)user;
    if (!IsWindow(dlg)) return;
    wchar_t *copy = _wcsdup(text ? text : L"");
    PostMessageW(dlg, WM_INSTALL_PROGRESS, (WPARAM)pct, (LPARAM)copy);
}

static DWORD WINAPI InstallThread(LPVOID param)
{
    HWND dlg = (HWND)param;
    g_installOk = Install(g_opt, GuiProgress, dlg);
    if (IsWindow(dlg)) PostMessageW(dlg, WM_INSTALL_DONE, g_installOk ? 1 : 0, 0);
    return 0;
}

static void CenterWindow(HWND hwnd)
{
    RECT rc; GetWindowRect(hwnd, &rc);
    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    SetWindowPos(hwnd, nullptr, (w - (rc.right - rc.left)) / 2,
                 (h - (rc.bottom - rc.top)) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
}

static INT_PTR CALLBACK SetupDlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_INITDIALOG:
        CenterWindow(dlg);
        SetDlgItemTextW(dlg, IDC_PATH_EDIT, g_opt.installDir.c_str());
        CheckDlgButton(dlg, IDC_CHK_AUTOSTART, BST_CHECKED);
        CheckDlgButton(dlg, IDC_CHK_CONTEXT, BST_CHECKED);
        CheckDlgButton(dlg, IDC_CHK_START, BST_CHECKED);
        SetPage(dlg, PG_WELCOME);
        return TRUE;

    case WM_INSTALL_PROGRESS: {
        wchar_t *text = (wchar_t *)lp;
        if (text) {
            SetDlgItemTextW(dlg, IDC_STATUS, text);
            free(text);
        }
        SendMessageW(GetDlgItem(dlg, IDC_PROGRESS), PBM_SETPOS, (WPARAM)(int)wp, 0);
        return TRUE;
    }
    case WM_INSTALL_DONE:
        g_installOk = (wp != 0);
        SetPage(dlg, PG_FINISH);
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BROWSE: {
            BROWSEINFOW bi; ZeroMemory(&bi, sizeof(bi));
            bi.hwndOwner = dlg;
            bi.lpszTitle = L"Installationsordner w\344hlen";
            bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
            LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
            if (pidl) {
                wchar_t path[MAX_PATH] = {0};
                if (SHGetPathFromIDListW(pidl, path))
                    SetDlgItemTextW(dlg, IDC_PATH_EDIT, path);
                CoTaskMemFree(pidl);
            }
            break;
        }
        case IDC_BACK:
            if (g_page == PG_OPTIONS) SetPage(dlg, PG_WELCOME);
            break;
        case IDC_NEXT:
            if (g_page == PG_WELCOME) {
                SetPage(dlg, PG_OPTIONS);
            } else if (g_page == PG_OPTIONS) {
                wchar_t path[MAX_PATH * 2] = {0};
                GetDlgItemTextW(dlg, IDC_PATH_EDIT, path, ARRAYSIZE(path));
                g_opt.installDir = path;
                if (g_opt.installDir.empty()) g_opt.installDir = L"C:\\LiveWallpaper";
                g_opt.autostart   = IsDlgButtonChecked(dlg, IDC_CHK_AUTOSTART) == BST_CHECKED;
                g_opt.contextMenu = IsDlgButtonChecked(dlg, IDC_CHK_CONTEXT) == BST_CHECKED;
                g_opt.startNow    = IsDlgButtonChecked(dlg, IDC_CHK_START) == BST_CHECKED;
                g_cancel = false;
                SetPage(dlg, PG_PROGRESS);
                HANDLE th = CreateThread(nullptr, 0, InstallThread, dlg, 0, nullptr);
                if (th) CloseHandle(th);
            } else if (g_page == PG_FINISH) {
                EndDialog(dlg, g_installOk ? 0 : 1);
            }
            break;
        case IDC_CANCEL:
            g_cancel = true;
            EndDialog(dlg, 2);
            break;
        }
        return TRUE;

    case WM_CLOSE:
        g_cancel = true;
        EndDialog(dlg, 2);
        return TRUE;
    }
    return FALSE;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------
static std::wstring DefaultInstallDir()
{
    wchar_t local[MAX_PATH] = {0};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr,
                                   SHGFP_TYPE_CURRENT, local)))
        return std::wstring(local) + L"\\LiveWallpaper";
    return L"C:\\LiveWallpaper";
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    g_inst = inst;

    wchar_t temp[MAX_PATH] = {0};
    GetTempPathW(ARRAYSIZE(temp), temp);
    g_setupLog = std::wstring(temp) + L"LiveWallpaper_Setup.log";
    SetupLog(L"=== Setup started ===");

    bool silent = false, uninstall = false;
    std::wstring overrideDir;
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"/S") == 0 || _wcsicmp(argv[i], L"-S") == 0) silent = true;
            else if (_wcsicmp(argv[i], L"/U") == 0 || _wcsicmp(argv[i], L"/UNINSTALL") == 0) uninstall = true;
            else if (_wcsnicmp(argv[i], L"/D=", 3) == 0) overrideDir = argv[i] + 3;
        }
        LocalFree(argv);
    }

    INITCOMMONCONTROLSEX icc; icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_PROGRESS_CLASS | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);
    CoInitialize(nullptr);

    DetectOs();

    if (uninstall) {
        std::wstring dir = overrideDir.empty() ? DefaultInstallDir() : overrideDir;
        bool ok = Uninstall(dir);
        if (!silent) {
            MessageBoxW(nullptr,
                ok ? L"Live Wallpaper Engine wurde deinstalliert."
                   : L"Deinstallation fehlgeschlagen.",
                L"Live Wallpaper - Deinstallation",
                MB_ICONINFORMATION | MB_OK);
        }
        CoUninitialize();
        return ok ? 0 : 1;
    }

    if (!g_supported) {
        std::wstring msg = L"Dieses Setup ist ausschlie\337lich f\374r Windows 10 "
            L"Enterprise LTSC 2019 (Build 17763, x64) bestimmt.\n\nErkannt: " + g_osLabel +
            L"\n\nDie Installation wurde abgebrochen.";
        SetupLog(L"OS gate failed - aborting");
        MessageBoxW(nullptr, msg.c_str(), L"Live Wallpaper - nicht unterst\374tztes System",
                    MB_ICONERROR | MB_OK);
        CoUninitialize();
        return 2;
    }

    g_opt.installDir = overrideDir.empty() ? DefaultInstallDir() : overrideDir;

    if (silent) {
        bool ok = Install(g_opt, nullptr, nullptr);
        SetupLog(L"Silent install result=%d", ok ? 1 : 0);
        CoUninitialize();
        return ok ? 0 : 1;
    }

    INT_PTR r = DialogBoxW(inst, MAKEINTRESOURCE(IDD_SETUP), nullptr, SetupDlgProc);
    SetupLog(L"GUI setup result=%ld", (long)r);
    CoUninitialize();
    return (int)r;
}
