# headset benchmark: fresh launch with env.txt, wait for the map, keep the headset awake (wake key),
# frames over 60 s from the log. Never runs when another app is in front.
param([string]$EnvText, [int]$LoadWait = 200)
$adb="$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk='com.l4d2vrport.left4dead2vr'
$envf=Join-Path $env:TEMP 'l4d2vr-env.txt'; [IO.File]::WriteAllText($envf, ($EnvText -replace '\\n',"`n"))
& $adb push $envf "/sdcard/Android/data/$pk/files/env.txt" | Out-Null
$ra = & $adb shell "dumpsys activity activities | grep ResumedActivity"
if ($ra -notmatch 'l4d2vrport') { "another app is in front, not testing: $ra"; exit 1 }
& $adb shell am force-stop $pk
& $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
$t=0; while ($t -lt $LoadWait) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 5; $t += 5 }
$get = { $l = & $adb shell "grep -E 'frames:' /sdcard/Android/data/$pk/files/log.txt | tail -1"; if ($l -match 'frames: (\d+) presented, \d+ VR pose waits, (\d+) eye') { @([int]$matches[1],[int]$matches[2]) } else { @(0,0) } }
$a = & $get
for ($i=0;$i -lt 15;$i++) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 4 }
$b = & $get
$w = (& $adb shell "dumpsys power | grep -E 'mWakefulness='").Trim()
$crash = & $adb shell "grep -c -E 'FATAL|HOST CRASH' /sdcard/Android/data/$pk/files/log.txt"
"fps ~ {0:N1}, eye pairs/s ~ {1:N1} ({2}; crash lines {3}; env: {4})" -f (($b[0]-$a[0])/60.0), (($b[1]-$a[1])/120.0), $w, $crash, ($EnvText -replace '\\n',' | ')