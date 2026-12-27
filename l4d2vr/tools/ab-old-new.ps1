# fps A/B on the headset: the current build against the build from before the lean translation
# (E:\l4d2vr\build-a64-pgo, which needs the old DLLs). Ends with the current build and DLLs.
param([int]$Pairs=2)
$adb="$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk='com.l4d2vrport.left4dead2vr'; $here=Split-Path -Parent $PSScriptRoot
$g='C:\Program Files (x86)\Steam\steamapps\common\Left 4 Dead 2'; $o='E:\l4d2vr\old-steam-20261210\headset'
$rel='bin/engine.dll','bin/studiorender.dll','left4dead2/bin/client.dll','left4dead2/bin/server.dll','left4dead2/bin/matchmaking.dll','left4dead2/bin/matchmaking_ds.dll'
function Set-Build([string]$w) {
  if ((& $adb shell "dumpsys vrpowermanager | grep '^State'") -match 'HEADSET_MOUNTED') { throw 'headset in use' }
  & $adb shell am force-stop $pk
  foreach ($r in $rel) { $src= if ($w -eq 'old') { "$o\$(Split-Path $r -Leaf)" } else { "$g\$($r -replace '/','\')" }; & $adb push $src "/sdcard/L4D2VR/$r" 2>$null | Out-Null
    if ((& $adb shell "sha256sum /sdcard/L4D2VR/$r").Split(' ')[0] -ne (Get-FileHash $src).Hash) { "BAD COPY $r" } }
  $apk= if ($w -eq 'old') { 'E:\l4d2vr\build-a64-pgo\l4d2vr-quest.apk' } else { 'E:\l4d2vr\build-a64\l4d2vr-quest.apk' }
  "$w install: " + (& $adb install -r $apk 2>$null | select -Last 1); & $adb shell appops set $pk MANAGE_EXTERNAL_STORAGE allow
}
try { foreach ($i in 1..$Pairs) { foreach ($w in 'new','old') { Set-Build $w; & "$here\tools\quest-gpu-test.ps1" 6>&1 | % { "$w  $_" } } } }
finally { Set-Build new }