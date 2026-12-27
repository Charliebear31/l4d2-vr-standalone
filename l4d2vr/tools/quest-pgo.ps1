# Remakes the PGO profile (E:\l4d2vr\pgo\l4d2.profdata) that build-quest.ps1 uses by default.
#  1. instrumented build in E:\l4d2vr\build-a64-pgogen (-Pgo gen; ~10 min, 393 MB .so)
#  2. installs it, plays c1m1 with cfg/pgo.cfg (god mode + 4 hordes) for -Minutes; main_android.c
#     writes <files>/l4d2.profraw every 60 s
#  3. pulls + merges it. Then run build-quest.ps1 as usual (and reinstall).
# Only when the headset is free (asleep, or only our own test running): it force-stops the game.
# Redo it after big host-code changes; changed functions just lose their profile until then.
param([int]$Minutes = 7, [switch]$NoBuild)
$ErrorActionPreference = 'Stop'
$adb = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"
$pk = 'com.l4d2vrport.left4dead2vr'; $fd = "/sdcard/Android/data/$pk/files"
$bin = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\ndk\30.0.16248370\toolchains\llvm\prebuilt\windows-x86_64\bin"
$here = Split-Path -Parent $PSScriptRoot
if (-not $NoBuild) {
  & "$here\tools\build-quest.ps1" -KeepGoing -Pgo gen -Dir E:\l4d2vr\build-a64-pgogen
}
$ErrorActionPreference = 'Continue'   # adb writes its progress to stderr: with Stop and redirected output that ends the script
$apk = 'E:\l4d2vr\build-a64-pgogen\l4d2vr-quest.apk'
if (-not (Test-Path $apk)) { throw "no $apk" }
$tmp = Join-Path $env:TEMP 'pgo.cfg'
[IO.File]::WriteAllText($tmp, "sv_cheats 1`nwait 600`ngod 1`n" + ("director_force_panic_event`nwait 2500`n" * 4))
& $adb shell "mkdir -p $fd/User/left4dead2/cfg"
& $adb push $tmp "$fd/User/left4dead2/cfg/pgo.cfg" | Out-Null
& $adb shell am force-stop $pk
& $adb install -r $apk | Select-Object -Last 1
& $adb shell appops set $pk MANAGE_EXTERNAL_STORAGE allow
& $adb shell "rm -f $fd/l4d2.profraw"
$envf = Join-Path $env:TEMP 'l4d2vr-env.txt'
[IO.File]::WriteAllText($envf, "L4D2_ARGS=+map c1m1_hotel +exec pgo`n"); & $adb push $envf "$fd/env.txt" | Out-Null
& $adb shell input keyevent KEYCODE_WAKEUP
& $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
Start-Sleep 30
[IO.File]::WriteAllText($envf, ''); & $adb push $envf "$fd/env.txt" | Out-Null
for ($i = 0; $i -lt $Minutes * 15; $i++) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 4 }
& $adb shell "grep 'pgo:' $fd/log.txt | tail -1"
& $adb shell am force-stop $pk
New-Item -ItemType Directory -Force E:\l4d2vr\pgo | Out-Null
& $adb pull "$fd/l4d2.profraw" E:\l4d2vr\pgo\l4d2-new.profraw | Select-Object -Last 1
& "$bin\llvm-profdata.exe" merge -o E:\l4d2vr\pgo\l4d2.profdata E:\l4d2vr\pgo\l4d2-new.profraw
if ($LASTEXITCODE -ne 0) { throw 'llvm-profdata failed' }
'profile ready: E:\l4d2vr\pgo\l4d2.profdata (now run tools\build-quest.ps1 and reinstall)'
