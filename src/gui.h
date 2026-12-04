// LiveWallpaper - modern configuration UI (Direct2D / DirectWrite)
//
// The engine (main.cpp) owns playback and config. This module only renders the
// picker window and calls back into the engine through the Host function table.

#pragma once

#include <windows.h>

namespace lwui {

struct Host {
    // Apply a video as wallpaper (loads it immediately and persists config.ini).
    void (*applyVideo)(const wchar_t *path);
    // 0 = fit (letterbox), 1 = fill (cover), 2 = stretch
    void (*setMode)(int mode);
    void (*setPaused)(int paused);
    void (*setAutostart)(int on);
    void (*setLibraryDir)(const wchar_t *dir);
    void (*exitApp)();
    const wchar_t *(*exeDir)();
};

// Returns false if Direct2D / DirectWrite could not be initialised.
bool Init(HINSTANCE inst, const Host &host);
void Shutdown();

// Push the current engine state into the UI. Safe before Show().
void SetState(const wchar_t *currentVideo, int mode, int paused,
              int autostart, const wchar_t *libraryDir);

void Show();

} // namespace lwui
