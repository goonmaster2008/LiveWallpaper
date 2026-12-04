param(
    [Parameter(Mandatory = $true)][string]$Root,
    [Parameter(Mandatory = $true)][string]$BuildDir,
    [Parameter(Mandatory = $true)][string]$Module,
    [Parameter(Mandatory = $true)][string]$Output,
    [string]$Wallpaper = '',
    [string]$SevenZip = 'C:\Program Files\7-Zip\7z.exe'
)

$ErrorActionPreference = 'Stop'
if (-not (Test-Path -LiteralPath $SevenZip)) { throw "7-Zip not found: $SevenZip" }
if (-not (Test-Path -LiteralPath $Module)) { throw "SFX module not found: $Module" }

# Pick the wallpaper to ship: explicit argument > wallpaper_*.mp4 in the root >
# the video currently configured in config.ini. This keeps a rebuild in sync
# with the video that is actually running on this machine.
if ([string]::IsNullOrWhiteSpace($Wallpaper)) {
    $candidates = @(Get-ChildItem -Path $Root -Filter 'wallpaper_*.mp4' -File)
    if ($candidates.Count -gt 0) {
        $wall = $candidates[0].FullName
    } else {
        $wall = ''
        $cfg = Join-Path $Root 'config.ini'
        if (Test-Path -LiteralPath $cfg) {
            foreach ($line in Get-Content -LiteralPath $cfg) {
                if ($line -match '^\s*video\s*=\s*(.+?)\s*$') { $wall = $Matches[1]; break }
            }
        }
    }
} else {
    $wall = $Wallpaper
}

$engine  = Join-Path $Root 'LiveWallpaper.exe'
$setup   = Join-Path $BuildDir 'setup_engine.exe'
$demo    = Join-Path $Root 'demo\flower.mp4'
$readme  = Join-Path $Root 'README.md'
foreach ($f in @($engine, $setup, $wall, $demo, $readme)) {
    if (-not $f -or -not (Test-Path -LiteralPath $f)) { throw "Missing build input: $f" }
}

$stage = Join-Path $BuildDir 'sfx'
if (Test-Path -LiteralPath $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Path (Join-Path $stage 'payload\demo') -Force | Out-Null

Copy-Item $setup  (Join-Path $stage 'setup_engine.exe')
Copy-Item $engine (Join-Path $stage 'payload\LiveWallpaper.exe')
Copy-Item $wall   (Join-Path $stage 'payload\wallpaper.mp4')
Copy-Item $demo   (Join-Path $stage 'payload\demo\flower.mp4')
Copy-Item $readme (Join-Path $stage 'payload\README.txt')

$cfgLines = @(
    ';!@Install@!UTF-8!',
    'Title="Live Wallpaper Engine Setup"',
    'GUIMode="1"',
    'InstallPath="%TEMP%\LiveWallpaperInstall"',
    'RunProgram="setup_engine.exe"',
    ';!@InstallEnd@!'
)
$cfg = Join-Path $stage 'sfx_config.txt'
[System.IO.File]::WriteAllText($cfg, ($cfgLines -join "`r`n") + "`r`n", [Text.Encoding]::ASCII)

$archive = Join-Path $stage 'payload.7z'
Push-Location $stage
try {
    & $SevenZip a -t7z -mx=1 -y $archive 'setup_engine.exe' 'payload' | Out-Null
    if ($LASTEXITCODE -ne 0) { throw '7-Zip archive creation failed' }
} finally { Pop-Location }

$moduleBytes  = [System.IO.File]::ReadAllBytes($Module)
$configBytes  = [System.IO.File]::ReadAllBytes($cfg)
$archiveBytes = [System.IO.File]::ReadAllBytes($archive)
$out = New-Object byte[] ($moduleBytes.Length + $configBytes.Length + $archiveBytes.Length)
[System.Array]::Copy($moduleBytes, 0, $out, 0, $moduleBytes.Length)
[System.Array]::Copy($configBytes, 0, $out, $moduleBytes.Length, $configBytes.Length)
[System.Array]::Copy($archiveBytes, 0, $out, ($moduleBytes.Length + $configBytes.Length), $archiveBytes.Length)
[System.IO.File]::WriteAllBytes($Output, $out)

Write-Host ("SFX created: {0} ({1:N0} bytes)" -f $Output, $out.Length)
