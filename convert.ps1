# Makes the Quest APK on your PC from your own copy of Left 4 Dead 2. Nothing from the game is downloaded or uploaded.
# usage: convert.ps1 [-Game <Left 4 Dead 2 folder>] [-Install] [-CheckOnly] [-Yes] [-Force]
#   -Install    also installs the APK on a connected headset and copies the game files to it
#   -CheckOnly  only says what is found and what would be downloaded
#   -Yes        download the tools without asking (Android's licence is still asked by Google's own tool)
#   -Force      go on although your game files are not the version this was made for
param([string]$Game = '', [switch]$Install, [switch]$CheckOnly, [switch]$Yes, [switch]$Force)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$root = $PSScriptRoot
$here = "$root\l4d2vr"
$bt = "$root\buildtools"
$work = "$root\work"
$dl = "$work\downloads"

function Stop-With([string]$why) { Write-Host "`n$why" -ForegroundColor Red; exit 1 }
function Say([string]$what) { Write-Host "`n== $what" -ForegroundColor Cyan }

if ($root -match '[\s()&;]') { Stop-With "This folder's path has a space or a bracket in it, which the build tools cannot handle:`n  $root`nMove the folder to a short plain path such as C:\l4d2vr and run again." }

# ---- the game
Say 'Looking for Left 4 Dead 2'
function Find-Game {
  $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
  $libs = @()
  if ($steam) {
    $libs += $steam
    $vdf = "$steam\steamapps\libraryfolders.vdf"
    if (Test-Path $vdf) { $libs += Select-String -Path $vdf -Pattern '"path"\s+"([^"]+)"' | ForEach-Object { $_.Matches[0].Groups[1].Value -replace '\\\\', '\' } }
  }
  foreach ($l in $libs) { $g = "$($l -replace '/', '\')\steamapps\common\Left 4 Dead 2"; if (Test-Path -LiteralPath "$g\left4dead2.exe") { return $g } }
}
if (-not $Game) { $Game = Find-Game }
if (-not $Game -or -not (Test-Path -LiteralPath "$Game\left4dead2.exe")) { Stop-With 'Left 4 Dead 2 was not found. Install it in Steam, or run: convert.ps1 -Game "<the Left 4 Dead 2 folder>"' }
Write-Host $Game

Say 'Checking the game version'
$bad = @()
foreach ($line in Get-Content "$here\tools\game-files.sha256") {
  $sum, $rel = $line -split '\s+', 2
  $p = Join-Path $Game ($rel -replace '/', '\')
  if (-not (Test-Path -LiteralPath $p) -or (Get-FileHash -LiteralPath $p).Hash -ne $sum) { $bad += $rel }
}
if ($bad.Count) {
  $msg = "$($bad.Count) game files differ from the version this converter was made for, for example: $(($bad | Select-Object -First 3) -join ', ')"
  if (-not $Force) { Stop-With "$msg`nSteam has probably updated the game (or a mod changed its DLLs). The result would very likely crash.`nCheck for a newer converter, or run with -Force to try anyway." }
  Write-Host $msg -ForegroundColor Yellow
} else { Write-Host 'matches' }

# ---- tools
$tools = @(
  @{ name = 'Java (JDK 21)';          need = "$bt\jdk\bin\java.exe";                 size = '200 MB' },
  @{ name = 'Ghidra 12.1.4';          need = "$bt\ghidra\support\analyzeHeadless.bat"; size = '540 MB' },
  @{ name = 'Ninja';                  need = "$bt\ninja\ninja.exe";                  size = '1 MB' },
  @{ name = 'Python';                 need = "$bt\python\python.exe";                size = '11 MB' },
  @{ name = 'Vulkan headers';         need = "$bt\vulkan-headers\include\vulkan\vulkan.h"; size = '3 MB' },
  @{ name = 'Android SDK and NDK';    need = "$bt\android-sdk\ndk\30.0.16248370\toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"; size = 'about 1 GB' },
  @{ name = 'OpenXR loader';          need = "$bt\android-sdk\openxr\1.1.65\jni\arm64-v8a\libopenxr_loader.so"; size = '3 MB' },
  @{ name = 'L4D2VR mod (V0.8.3)';    need = "$here\modzip\d3d9.dll";                size = '6 MB' }
)
$missing = @($tools | Where-Object { -not (Test-Path $_.need) })
Say 'Tools'
foreach ($t in $tools) { Write-Host ('{0,-24} {1}' -f $t.name, $(if (Test-Path $t.need) { 'here' } else { "to download, $($t.size)" })) }
$free = [int]((New-Object IO.DriveInfo ([IO.Path]::GetPathRoot($root))).AvailableFreeSpace / 1GB)
Write-Host "free disk space: $free GB (about 20 GB is needed)"
if ($CheckOnly) { exit 0 }
if ($free -lt 20) { Stop-With 'Not enough free disk space.' }

if ($missing.Count -and -not $Yes) {
  Write-Host "`nThey come from their makers (Google, Adoptium, the NSA's Ghidra releases, python.org, Khronos, GitHub) into:`n  $bt"
  if ((Read-Host 'Download them now? (y/n)') -notmatch '^[yY]') { Stop-With 'Stopped. Nothing was downloaded.' }
}
New-Item -ItemType Directory -Force $bt, $dl | Out-Null

function Get-File([string]$url, [string]$file, [string]$sha256 = '') {
  $out = "$dl\$file"
  if (-not (Test-Path $out)) {
    Write-Host "downloading $file"
    & curl.exe -L --fail --retry 3 -o "$out.part" $url
    if ($LASTEXITCODE -ne 0) { Stop-With "Download failed: $url" }
    Move-Item -LiteralPath "$out.part" -Destination $out
  }
  if ($sha256 -and (Get-FileHash $out).Hash -ne $sha256) { Stop-With "$out is not the expected file (wrong checksum). Delete it and run again." }
  return $out
}
# unzips into a new folder, then moves the wanted folder (or the only one inside) into place
function Expand-To([string]$zip, [string]$dest, [switch]$Inner) {
  $tmp = "$dl\unzip-$([IO.Path]::GetRandomFileName())"
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  [IO.Compression.ZipFile]::ExtractToDirectory($zip, $tmp)
  $src = if ($Inner) { (Get-ChildItem $tmp -Directory | Select-Object -First 1).FullName } else { $tmp }
  New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
  if (Test-Path $dest) { Stop-With "$dest exists but is incomplete. Delete that folder and run again." }
  Move-Item -LiteralPath $src -Destination $dest
}

if (-not (Test-Path $tools[0].need)) { Say 'Java'; Expand-To (Get-File 'https://api.adoptium.net/v3/binary/latest/21/ga/windows/x64/jdk/hotspot/normal/eclipse' 'jdk21.zip') "$bt\jdk" -Inner }
if (-not (Test-Path $tools[1].need)) { Say 'Ghidra'; Expand-To (Get-File 'https://github.com/NationalSecurityAgency/ghidra/releases/download/Ghidra_12.1.4_build/ghidra_12.1.4_PUBLIC_20260921.zip' 'ghidra.zip' 'DDAC49F903DA9D5BAC833E5CC79395098B9C33CFD3279BE5F31BD00387D2D4DB') "$bt\ghidra" -Inner }
if (-not (Test-Path $tools[2].need)) { Say 'Ninja'; Expand-To (Get-File 'https://github.com/ninja-build/ninja/releases/download/v1.13.2/ninja-win.zip' 'ninja.zip' '07FC8261B42B20E71D1720B39068C2E14FFCEE6396B76FB7A795FB460B78DC65') "$bt\ninja" }
if (-not (Test-Path $tools[3].need)) { Say 'Python'; Expand-To (Get-File 'https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip' 'python.zip') "$bt\python" }
if (-not (Test-Path $tools[4].need)) { Say 'Vulkan headers'; Expand-To (Get-File 'https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.340.zip' 'vulkan-headers.zip') "$bt\vulkan-headers" -Inner }
$env:JAVA_HOME = "$bt\jdk"
if (-not (Test-Path $tools[5].need)) {
  Say "Android SDK and NDK (Google's tool asks you to accept its licence)"
  $cl = "$bt\android-cmdline"
  if (-not (Test-Path "$cl\bin\sdkmanager.bat")) { Expand-To (Get-File 'https://dl.google.com/android/repository/commandlinetools-win-11076708_latest.zip' 'cmdline-tools.zip') $cl -Inner }
  & "$cl\bin\sdkmanager.bat" "--sdk_root=$bt\android-sdk" 'ndk;30.0.16248370' 'build-tools;36.1.0' 'platforms;android-34' 'platform-tools'
  if (-not (Test-Path $tools[5].need)) { Stop-With 'The Android tools were not installed (was the licence accepted?).' }
}
if (-not (Test-Path $tools[6].need)) { Say 'OpenXR loader'; Expand-To (Get-File 'https://repo1.maven.org/maven2/org/khronos/openxr/openxr_loader_for_android/1.1.65/openxr_loader_for_android-1.1.65.aar' 'openxr-loader.zip') "$bt\android-sdk\openxr\1.1.65" }
if (-not (Test-Path $tools[7].need)) {
  Say 'L4D2VR mod'
  $zip = Get-File 'https://github.com/keyou91/l4d2vr/releases/download/V0.8.3/l4d2vr.zip' 'l4d2vr.zip' '56F4AEB9495A059408687F0170A5A313B18B0D513607F24124BDCFCE78C46F6D'
  $tmp = "$dl\mod-$([IO.Path]::GetRandomFileName())"
  Add-Type -AssemblyName System.IO.Compression.FileSystem
  [IO.Compression.ZipFile]::ExtractToDirectory($zip, $tmp)
  New-Item -ItemType Directory -Force "$here\modzip" | Out-Null
  Copy-Item "$tmp\*" "$here\modzip" -Recurse -Force
}

# ---- translate and build
$env:L4D2_WORK = $work
$env:L4D2_GAME = $Game
$log = "$work\convert.log"
Say "Translating the game's code to C (long: expect around an hour, more on a slower PC)"
$mods = Get-Content "$here\dll-bases.txt" | ForEach-Object { ($_ -split '#')[0].Trim() } | Where-Object { $_ } | ForEach-Object { ($_ -split '\s+')[0] }
# a finished module keeps a mark, so a second run goes on where the first one stopped
$todo = @($mods | Where-Object { -not (Test-Path "$work\bin\$_\done.txt") })
$n = $mods.Count - $todo.Count
foreach ($m in $todo) {
  $n++
  Write-Host "[$n/$($mods.Count)] $m"
  & "$here\tools\translate.ps1" -Only $m *>> $log
  if (-not (Test-Path "$work\bin\$m\gen\gen_table.c")) { Stop-With "Translating $m failed. See $log and $work\bin\$m\*.log" }
  Set-Content "$work\bin\$m\done.txt" 'ok'
}

Say 'Compiling and packaging the APK (long)'
& "$here\tools\build-quest.ps1"
$apk = "$work\build-a64\l4d2vr-quest.apk"
if (-not (Test-Path $apk)) { Stop-With 'The APK was not built.' }
Copy-Item $apk "$root\L4D2VR-Quest.apk" -Force
Say "Done: $root\L4D2VR-Quest.apk"
Write-Host 'This APK holds code made from your copy of the game. Keep it to yourself.'

# ---- headset
if ($Install) {
  $adb = "$bt\android-sdk\platform-tools\adb.exe"
  Say 'Installing on the headset'
  if (-not (& $adb devices | Select-String "`tdevice$")) { Stop-With 'No headset found. Turn on developer mode, plug it in, allow USB debugging in the headset, and run again with -Install.' }
  & $adb install -r "$root\L4D2VR-Quest.apk"
  if ($LASTEXITCODE -ne 0) { Stop-With 'Installing failed (see the message above).' }
  Say 'Copying the game files (about 14 GB, long)'
  & "$here\tools\push-quest.ps1" -Game $Game
} else {
  Write-Host 'To put it on your headset, plug it in and run Convert.bat again with -Install.'
}
