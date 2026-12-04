# Handoff — Live Wallpaper Engine (state as of 2026-11-17, ~11:45)

This document is written for the next AI/engineer picking this up. Read it fully
before changing code. It documents what actually works, what was disproven, and
exactly how to verify results on this machine.

---

## 1. Goal

Native Windows live wallpaper: play a user `.mp4` **behind the desktop icons**.

- Target machine: Windows 10 Enterprise LTSC 2019, build 17763.7314, x64.
- Toolchain: TDM-GCC / MinGW-w64 10.3.0 at `C:\TDM-GCC-64` (no Visual Studio).
- Project folder: `C:\users\tmgDefaultProfile\Documents\Standardprojekt\LiveWallpaper`
- Current video: `C:\Users\tmgDefaultProfile\Downloads\remielle-dan-smile.1920x1080.mp4`

## 2. Current status: WORKING (last verified with a screenshot)

As of the last verified run:

- The video renders on the desktop and animates (~2500 of 8160 sampled pixels
  changed over 2 s).
- **Desktop icons are visible and on top of the video** (verified in a real
  screenshot with app windows hidden).
- Looping works: `Loop restart hr=0x00000000` every ~18.5 s.
- The engine survives being started hidden; it creates the window, parents it
  into the desktop layer and starts decoding.

### Final state at handoff (PC shut down)

The last build completed and the engine was restarted successfully with the
`SetDIBitsToDevice` 1:1 fast path in `PaintVideo()`. Latest log tail:

```
Desktop host: background WorkerW 00000000000c048a (was 0000000000010010)
Playable path: '...\cache\wallpaper_24031626e840ce8b.mp4'
Native video 1920x1080
Decoding RGB32 1920x1080 stride=7680
Decoder started for '...'
Video size 1920x1080
```

Measured CPU **86.5 % of one core**, memory 140 MB — the fast path did **not**
reduce CPU meaningfully, so the cost is decode + full-frame blit, not scaling.
The engine was left running when the machine shut down; it is **not** started
automatically unless `install.bat` was run, so after boot start it with:

```powershell
cd C:\users\tmgDefaultProfile\Documents\Standardprojekt\LiveWallpaper
Start-Process .\LiveWallpaper.exe
```

**First thing to do:**

```powershell
cd C:\users\tmgDefaultProfile\Documents\Standardprojekt\LiveWallpaper
Get-Content .\LiveWallpaper.log -Tail 12
Get-Process LiveWallpaper | Select-Object Id,CPU,WorkingSet64
```

Expected log lines after a good start:

```
MFStartup hr=0x00000000
Video window created: 0000000000xxxxxx
Desktop host: background WorkerW 0000000000xxxxxx (was ...)
Playable path: '...\cache\wallpaper_24031626e840ce8b.mp4'
LoadVideo '...' thread=0000000000000xxx
Native video 1920x1080
Decoding RGB32 1920x1080 stride=7680
Decoder started for '...'
Video size 1920x1080
```

Then re-verify visually (see §8). CPU was ~85 % of one core before the fast-path
change; if it is still ~85 %, further optimisation is optional (see §9).

## 3. Root cause that took the longest (do not regress this)

**EVR / MFPlay presents a completely black client area on this machine — in ANY
window.** Proven by `C:\Temp\opencode\mfplay_test.cpp` (plain
`WS_OVERLAPPEDWINDOW | WS_EX_TOPMOST`, 1280x720, restored and foregrounded):
its client area measured `avg=0.0, min=0, max=0` (pure black), while the video
clock still advanced and `MFP_EVENT_TYPE_PLAYBACK_ENDED` fired normally.

Consequences:

- Do **not** go back to `IMFPMediaPlayer` / `MFPCreateMediaPlayer` / EVR.
- Decoding, not rendering, was never the problem.
- Earlier "it renders here" conclusions were false positives: measurements were
  taken over an OpenCode/Firefox/paint.net window that was covering the test
  window. Never trust brightness numbers without hiding other windows.

### The working architecture (current code)

```
IMFSourceReader (video stream only)
    -> SetCurrentMediaType(..., MFVideoFormat_RGB32)
    -> ReadSample in a worker thread, paced by sample timestamps
    -> copy into g_frame (top-down 32-bit BGRA, guarded by g_frameLock)
    -> InvalidateRect(g_videoWnd)
    -> WM_PAINT: SetDIBitsToDevice (1:1) or StretchDIBits (scaled)
```

- Window: real `WS_CHILD` of the **background WorkerW** (full-screen WorkerW with
  no `SHELLDLL_DefView`, sibling of the icon host, parent/owner = `Progman`).
  That layer composites above the static wallpaper and below the icons.
- `g_videoWnd` is created as `WS_POPUP` first, then `SetParent()` + style rewritten
  to `WS_CHILD`. The style write must happen **after** `SetParent()` or it is
  reverted. `SetParent()` alone leaves it an owned popup, which lands *above* the
  icon host and covers the icons — that was a real bug that was fixed.
- Timer (2 s) re-embeds if the parent WorkerW changed (Explorer rebuild) and
  recreates the window + reloads the video if it was destroyed.

## 4. Files

| Path | Role |
|---|---|
| `LiveWallpaper\src\main.cpp` | Entire engine (single file, ~1050 lines) |
| `LiveWallpaper\build.bat` | MinGW build (`g++ ... -lole32 -luuid -lshell32 -lcomdlg32 -lmfplat -lmfreadwrite -lmfuuid -lmf`) |
| `LiveWallpaper\config.ini` | `video=`, `mode=fit|fill|stretch`, `mute`, `volume`, `loop` |
| `LiveWallpaper\LiveWallpaper.log` | Runtime diagnostics (append mode; clear it before each test) |
| `LiveWallpaper\cache\wallpaper_24031626e840ce8b.mp4` | Remuxed copy with silent AAC track |
| `LiveWallpaper\README.md` | User-facing docs (still partly describes the old MFPlay design — should be updated) |
| `LiveWallpaper\install.bat` / `uninstall.bat` | Autostart + context menu registration |

Diagnostic helper scripts (delete when done):
`C:\Temp\opencode\deskcap.ps1`, `zrel.ps1`, `icons.ps1`, `childdump.ps1`,
`mfplay_test.cpp/.exe`, `tree.ps1`.

## 5. Important code facts / gotchas

- **MinGW `fwprintf`**: use `%ls` for `wchar_t*`, `%p` for handles. The `Log()`
  helper is at the top of `main.cpp`; it appends to `LiveWallpaper.log`.
- **`GetParent()` on a popup returns the owner.** Use `GetAncestor(h, GA_PARENT)`
  when you need the real parent. Which is why `FindDesktopWorkerW()` accepts either
  `GetParent(h) == progman` **or** `GetAncestor(h, GA_PARENT) == progman`.
- The background WorkerW test: class `WorkerW`, has **no** `SHELLDLL_DefView`
  child, is visible, and its rect is at least screen-sized. There are dozens of
  hidden 136x39 `WorkerW` decoys; do not pick those.
- `Start-Process -WindowStyle Hidden` sets `STARTUPINFO.wShowWindow = SW_HIDE`,
  which makes Windows override the **first** `ShowWindow()` call in the process.
  Keep calling `ShowWindow(g_videoWnd, SW_SHOW)` after attaching (the code does).
- The decoder thread creates its own `IMFSourceReader` (in
  `DecodeThreadProc -> OpenReader`) so nothing COM-related crosses apartments.
  `CoInitializeEx(..., COINIT_MULTITHREADED)` in the thread,
  `COINIT_APARTMENTTHREADED` on the UI thread.
- `StopDecoder()` (stop flag + `WaitForSingleObject(..., 5000)`) **must** run
  before releasing the reader or `MFShutdown()`. It is called from `LoadVideo`,
  `WM_DESTROY` and `wWinMain` exit.
- Pacing: sample timestamps against `QueryPerformanceCounter`; sleeps in ≤20 ms
  slices and checks `g_stopRequest`. Resets the time base on loop/pause.
- `WM_ERASEBKGND` returns 1 unconditionally; `WM_PAINT` draws the frame (or black
  when no frame yet).
- `ApplyGeometry()` uses the **parent's client rect** when the window is a child
  (background WorkerW is 1920x1080 at 0,0), otherwise the virtual screen.
- Log timestamps come from `GetLocalTime`, so they are local time.

## 6. Build + run

```powershell
cd C:\users\tmgDefaultProfile\Documents\Standardprojekt\LiveWallpaper
taskkill /IM LiveWallpaper.exe /F 2>$null
.\build.bat                              # must print: BUILD OK -> LiveWallpaper.exe
Set-Content .\LiveWallpaper.log -Value ""   # clear log
Start-Process .\LiveWallpaper.exe -WindowStyle Hidden
Start-Sleep -Seconds 6
Get-Content .\LiveWallpaper.log
```

Build must be silent apart from the two banner lines. If it fails, the most
common cause is a leftover reference to the removed MFPlay globals
(`g_player`, `g_callback`, `g_createPlayer`, `g_mfplay`, `ApplyPlayerSettings`) —
all of that was deleted and replaced by the source-reader pump.

## 7. Known limitations / optional cleanup

1. **No audio at all.** The old `mute`/`volume` settings are parsed and written but
   ignored (only the video stream is selected). A live wallpaper is normally
   silent, so this is acceptable; document it or implement an audio path later.
2. **Silent-AAC remux is now unnecessary but still active.** `MakePlayable()` /
   `AddSilentAudio()` exist because MFPlay rejected video-only MP4s. The source
   reader does not need it. Simplest cleanup: call `OpenReader(path)` directly and
   delete `MakePlayable()` usage (keep the cache file or ignore it). Only do this
   after re-testing the original video-only file, and note that the remux pass is
   expensive on first run.
3. **CPU**: ~0.86 core for 1080p software H.264 + GDI blit; the
   `SetDIBitsToDevice` 1:1 fast path did not change this measurably. Ideas if
   needed: skip repaint when the frame timestamp did not change; decode at a
   30 fps cap; avoid the per-row copy when `MF_MT_DEFAULT_STRIDE > 0` (pass the
   locked buffer straight to `SetDIBitsToDevice` while holding the lock);
   `MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING`.
4. **README.md is stale** (still says MFPlay/EVR and that remuxing is required for
   playback). Update the "How it works" table and the "Videos without an audio
   track" section to describe the source-reader + GDI design.
5. **Autostart/context menu** (`install.bat`) was written for the old design but the
   mechanism (registry Run key + `"LiveWallpaper.exe" "%1"` verb + `handoff.txt`) is
   unchanged and should still work. Not re-tested this session.
6. Multi-monitor uses the virtual-screen rect only in the top-level fallback; in
   child mode it uses the WorkerW client rect (primary monitor).

## 8. How to verify correctly (critical)

Brightness/region checks are only valid if nothing else covers the desktop. Use
the existing script, which hides OpenCode, Firefox, Explorer windows, Task Manager
and app frames, takes two screenshots 2 s apart, and reports changed samples:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File C:\Temp\opencode\deskcap.ps1
```

It writes `C:\Temp\opencode\desk1.png` and `desk2.png`, prints
`hidden=N animatedSamples=X/8160`, and restores the windows afterwards.

Then **look at `desk1.png` with the image reader**. Success criteria:

- the anime wallpaper is visible across the desktop,
- the desktop icons are visible on top (Papierkorb, Twinkle Tray, OpenCode,
  GUI Wallet, ShareX, LeopoldiCoin, Core Temp),
- `animatedSamples` is in the hundreds or thousands (not <100).

Extra checks:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File C:\Temp\opencode\zrel.ps1   # z-order: video must be BELOW the icon-host WorkerW
powershell -NoProfile -ExecutionPolicy Bypass -File C:\Temp\opencode\icons.ps1  # ListView "FolderView" must show 7 items, visible
```

Rule of thumb: if the screenshot shows a black desktop **and** no icons, the video
window is above the icon host (z-order bug). If it shows a black desktop **with**
icons, the video is not being painted (frame/repaint bug).

## 9. History of disproven approaches (do not repeat)

| Approach | Result |
|---|---|
| MFPlay/EVR into a `WS_CHILD` of a WorkerW | Black surface (white GDI fill proved the window itself was visible) |
| MFPlay/EVR into a top-level popup inserted below the icon host | Black surface; also covered the icons |
| MFPlay in a plain top-level window (`mfplay_test.exe`) | Black surface — proves EVR is broken machine-wide |
| Top-level popup above the icon host | Renders, but hides the icons |
| **`WS_CHILD` of the background WorkerW + GDI blit** | **Works: video behind icons, icons interactive** |

Earlier "successful" measurements were false positives caused by the OpenCode,
Firefox or paint.net windows covering the test area. Also never use
`Shell.Application.MinimizeAll()` — it can minimize the WorkerW and break the
desktop for the rest of the session (reboot/restart Explorer to recover).

## 10. Suggested next steps, in order

1. Confirm the in-flight build/restart actually started cleanly (log + process).
2. Re-run `deskcap.ps1` and confirm with your own eyes that video + icons are both
   visible and that `animatedSamples` is high.
3. Measure CPU again; if ≥80 % of a core, apply one of the §7.3 optimisations.
4. Update `README.md` to the new architecture (EVR is not used; no remux needed).
5. Optional: drop `MakePlayable()` from the playback path, then delete the stale
   `cache\*.mp4` if the original file opens fine.
6. Clean up the diagnostic scripts in `C:\Temp\opencode`.
7. Leave the engine running with the target video and `config.ini` pointing at
   `C:\Users\tmgDefaultProfile\Downloads\remielle-dan-smile.1920x1080.mp4`.
