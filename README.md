# Live Wallpaper Engine – fertiggestellt

Native Desktop-Video-Hintergrund für **genau diese Windows-Version**:

> **Windows 10 Enterprise LTSC 2019, Build 17763, x64**
> (`rs5_release`, EnterpriseS)

Das Video läuft **hinter den Desktop-Symbolen**; die Symbole bleiben sichtbar und
bedienbar. Der Engine ist in C++ mit MinGW/TDM-GCC gebaut und benötigt zur
Laufzeit nichts weiter als die mitgelieferten Dateien.

---

## 1. Installation (empfohlen): `LiveWallpaper_Setup.exe`

Die fertige, **einzelne EXE** im Projektordner:

```
LiveWallpaper_Setup.exe     (~16 MB, 7-Zip-SFX mit Assistent + Engine + Wallpaper + Demo)
```

Einfach doppelklicken: Die SFX entpackt sich selbst, startet den
Setup-Assistenten und räumt das temporäre Entpackverzeichnis danach auf.
Der Assistent prüft zuerst das Betriebssystem:

* **Erlaubt:** Build `17763` **und** 64-Bit (`x64`).
* **Abgelehnt:** jede andere Windows-Version – mit klarer Fehlermeldung, ohne
  Dateien zu schreiben. Erkanntes System wird im Willkommensdialog angezeigt.

Der Assistent fragt den Installationsordner ab (Standard:
`%LOCALAPPDATA%\LiveWallpaper`) und bietet drei Optionen:

* Autostart beim Anmelden (HKCU\Run, `LiveWallpaper`)
* Kontextmenü „Set as Live Wallpaper" für `.mp4/.mkv/.avi/.wmv/.webm`
* Engine direkt nach der Installation starten

### Silent / Deployment

```bat
LiveWallpaper_Setup.exe /S
LiveWallpaper_Setup.exe /S /D=C:\LiveWallpaper
```

`/S` = keine Oberfläche, `/D=` = Zielordner. Exit-Code `0` = Erfolg,
`2` = falsche Windows-Version, `1` = Fehler.

### Was installiert wird

| Datei | Zweck |
|---|---|
| `LiveWallpaper.exe` | Engine |
| `wallpaper.mp4` | Standard-Wallpaper (wird in `config.ini` eingetragen) |
| `demo\flower.mp4` | Kleine Demo-Datei für den Video-Picker |
| `README.txt` | Diese Dokumentation |
| `config.ini` | Wird vom Setup neu geschrieben (Pfad zeigt ins Installationsverzeichnis) |
| `LiveWallpaper_Setup.exe` | Kopie des Setup-Assistenten für die Deinstallation |

Zusätzlich: Startmenü-Verknüpfungen, Autostart, Kontextmenü und ein Eintrag
unter *Apps & Features* (HKCU\Uninstall\LiveWallpaper).

### Deinstallation

* Startmenü → **Uninstall Live Wallpaper**, oder
* `LiveWallpaper_Setup.exe /U` (bzw. `/U /S /D=<Ordner>` für stumm)

Dabei werden Engine-Prozess, Autostart, Kontextmenü, Verknüpfungen, Registry
und Installationsordner entfernt.

---

## 2. Bedienung

Nach dem Start liegt das Video hinter den Icons. Unten rechts erscheint ein
Tray-Symbol:

* **Select video...** – Video auswählen (oder Rechtsklick auf eine Videodatei →
  *Set as Live Wallpaper*)
* **Pause / Resume**
* **Fit-Modus** – `fit` (letterbox), `fill` (crop), `stretch`
* **Reload config**, **config.ini bearbeiten**, **Autostart**, **Exit**

`config.ini` liegt neben der EXE und wird beim Video-Wechsel automatisch
aktualisiert:

```ini
[wallpaper]
video=C:\Users\<name>\AppData\Local\LiveWallpaper\wallpaper.mp4
mode=fit
mute=1
volume=100
loop=1
library=C:\Users\<name>\AppData\Local\LiveWallpaper
```

---

## 3. Funktionsweise (Kurzfassung)

| Teil | Technik |
|---|---|
| Dekodierung | Media Foundation **Source Reader** (`IMFSourceReader`) → RGB32 in einem Worker-Thread. EVR/MFPlay wird **nicht** verwendet (liefert auf Build 17763 schwarze Flächen). |
| Ausgabe | GDI-Blit (`SetDIBitsToDevice` / `StretchDIBits`) im `WM_PAINT`. |
| Desktop-Einbettung | `0x052C` an `Progman`, danach wird das Video-Fenster als echtes `WS_CHILD` der **background WorkerW** eingehängt – über dem statischen Wallpaper, unter den Icons. |
| Icons | Bleiben vollständig interaktiv. Ein 2-Sekunden-Timer hängt das Fenster nach einem Explorer-Neustart automatisch wieder ein. |
| Loop | Bei `MF_SOURCE_READERF_ENDOFSTREAM` → Position 0, weiter. |
| Single-Instance | Mutex + `handoff.txt`; ein zweiter Start mit Videopfad übergibt ihn an die laufende Instanz. |

Details, Fallstricke und Verifikationsschritte stehen in [`HANDOFF.md`](HANDOFF.md).

---

## 4. Aus Quellen bauen

Toolchain: **TDM-GCC / MinGW-w64 10.3.0** unter `C:\TDM-GCC-64`, PowerShell 5+
und 7-Zip unter `C:\Program Files\7-Zip\7z.exe`.

```bat
build.bat                      :: nur die Engine -> LiveWallpaper.exe
installer\build_installer.bat  :: Engine + Setup -> LiveWallpaper_Setup.exe
```

Der Installer-Build kompiliert `installer\setup.cpp` + `installer\setup.rc` zum
Assistenten `setup_engine.exe`. `tools\build_sfx.ps1` legt dann das Payload
(Engine, Wallpaper, Demo, README) in einem `payload`-Ordner ab, packt es mit
7-Zip und hängt es zusammen mit `installer\7zSD.sfx` an
`LiveWallpaper_Setup.exe`. Der finale Installer ist eine 7-Zip-SFX, die sich
selbst entpackt und den Assistenten startet. Das Setup unterstützt zusätzlich
einen `payload`-Ordner direkt neben der EXE (Fallback, falls eine Umgebung die
SFX-EXE blockiert).

Das Build-Skript legt während des Bauens kurz einen lokalen
Defender-Ausschluss für `C:\Temp\LiveWallpaperBuild` an und entfernt ihn
anschließend wieder (siehe nächster Abschnitt).

---

## 5. Defender / Signatur

Frisch kompilierte, **unsignierte** MinGW-Binärdateien, die den Desktop-Layer
und die Registry berühren, können von Defender/Cloud-ML als
`Trojan:Win64/SpyLoader!pz` gemeldet werden. Das betrifft vor allem die Engine,
manchmal auch das Setup.

* Der hier gebaute 7-Zip-SFX-Installer lag im Funktionstest stabil im
  Projektordner und lief ohne dauerhaften Ausschluss. Früheren direkten
  Builds (setup_raw.exe / angehängtes Payload) wurde auf dem Netzlaufwerk
  teilweise der Zugriff verweigert; deshalb ist der Auslieferungspfad jetzt
  die SFX-Variante.
* Falls ein Zielsystem die Datei blockiert: während der Verteilung einen
  Defender-Ausschluss für den Installationsordner setzen
  (`Add-MpPreference -ExclusionPath "<Ordner>"`) oder – besser – die EXE mit
  einem gültigen Code-Signing-Zertifikat signieren.
* Das Setup ändert selbst **keine** Defender-Einstellungen.

---

## 6. Bekannte Grenzen

* **Kein Ton.** Der Source Reader wählt nur den Videostream; `mute`/`volume`
  bleiben aus Kompatibilitätsgründen in der Config.
* **CPU.** 1080p-H.264 in Software + GDI-Blit braucht ca. 0,85–1,0 Kern.
* **Monitor.** Als Kind der background WorkerW wird deren Client-Rect
  verwendet (Primärmonitor); Multi-Monitor nutzt nur im Fallback die
  Virtual-Screen-Größe.
* **Remux.** Videos ohne Audio werden einmalig in `cache\` mit einer stillen
  AAC-Spur versehen (stream-copy, kein Qualitätsverlust). Der Source Reader
  braucht es nicht, es ist aber als Kompatibilitätsmaßnahme geblieben.

---

## 7. Dateiübersicht

```
LiveWallpaper_Setup.exe       fertiger Installer (dies ist die auslieferbare Datei)
LiveWallpaper.exe             kompilierte Engine
src\main.cpp                  Engine: Playback, Desktop-Embedding, Tray
src\gui.cpp / gui.h           Direct2D-Einstellungsfenster
installer\setup.cpp/.rc       Quellen des Setup-Assistenten
installer\build_installer.bat Baut den Installer (SFX)
installer\7zSD.sfx            7-Zip-SFX-Modul für den Installer
tools\build_sfx.ps1           Stagt das Payload und baut die SFX-EXE
build.bat                     Baut nur die Engine
config.ini                    Settings (im Projektordner nur für Dev-Läufe)
demo\flower.mp4               Demo-Clip
wallpaper_*.mp4               Standard-Wallpaper (Payload-Quelle)
cache\                        vom Engine erzeugte Remux-Kopien
_old\                         alte Duplikate und frühere Setup-Versuche (nicht benötigt)
```

---

## 8. Fehlersuche

* **Kein Bild:** `LiveWallpaper.log` im Installationsordner prüfen (`hr=0x...`).
* **Video über den Icons:** passiert nach Explorer-Neustart; der 2-Sekunden-
  Timer korrigiert es. Sonst Engine neu starten.
* **Setup startet nicht:** Windows-Version prüfen (nur Build 17763 x64) bzw.
  Defender-Meldung beachten (Abschnitt 5).
* **Setup-Log:** `%TEMP%\LiveWallpaper_Setup.log` enthält Versionsprüfung,
  Payload und jeden Installationsschritt.
* **Restlos entfernen:** `LiveWallpaper_Setup.exe /U`, danach den Ordner
  `%LOCALAPPDATA%\LiveWallpaper` löschen (falls eine Datei noch gesperrt war).

---

## 9. Lizenz

Der Quellcode dieses Projekts steht unter der **MIT-Lizenz** – siehe
[`LICENSE`](LICENSE).

Davon ausgenommen ist die mitgelieferte `installer/7zSD.sfx`: Sie ist das
SFX-Modul aus [7-Zip](https://www.7-zip.org/) und unterliegt dessen
**LGPL**-Lizenz.
