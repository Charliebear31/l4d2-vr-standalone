# Sleeps and wakes the headset while c1m1 loads, -Runs times; says if the game froze (no frame for 30 s while awake).
param([int]$Runs = 4, [string[]]$Lines = @(), [int]$At = 400)
$adb = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk = 'com.l4d2vrport.left4dead2vr'; $fd = "/sdcard/Android/data/$pk/files"
New-Item -ItemType Directory -Force E:\l4d2vr\hang | Out-Null; $e = 'E:\l4d2vr\hang\env.txt'
function Get-Counts { $l = & $adb shell "grep 'frames:' $fd/log.txt | tail -1"; if ($l -match 'frames: (\d+) presented.* (\d+) eye submits') { @([int]$Matches[1], [int]$Matches[2]) } else { @(0, 0) } }
foreach ($r in 1..$Runs) {
  if ((& $adb shell "dumpsys vrpowermanager | grep '^State'") -match 'HEADSET_MOUNTED') { throw 'headset in use' }
  & $adb shell am force-stop $pk
  [IO.File]::WriteAllText($e, ((@('L4D2_ARGS=+map c1m1_hotel') + $Lines) -join "`n") + "`n"); & $adb push $e "$fd/env.txt" 2>$null | Out-Null
  & $adb shell "rm -f $fd/log.txt"; & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 3; & $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
  $sl = 0; $t0 = Get-Date; $res = 'timeout'
  while (((Get-Date) - $t0).TotalSeconds -lt 150) {
    $c = Get-Counts
    if ($sl -lt 3 -and $c[0] -gt ($At + 150 * $sl) -and $c[1] -eq 0) { & $adb shell input keyevent KEYCODE_SLEEP; Start-Sleep 4; & $adb shell input keyevent KEYCODE_WAKEUP; $sl++ }
    & $adb shell input keyevent KEYCODE_WAKEUP
    if ((& $adb shell "grep -c 'no frame for 30 s' $fd/log.txt") -match '^[1-9]') { $res = 'FROZE'; & $adb pull "$fd/log.txt" "E:\l4d2vr\hang\froze$r.txt" 2>$null | Out-Null; break }
    if ($c[1] -gt 600) { $res = 'ok'; break }
    Start-Sleep 2
  }
  "run ${r}: $res after $([int]((Get-Date)-$t0).TotalSeconds) s, $sl sleeps, frames $($c -join '/'), session changes $(& $adb shell "grep -c 'session state' $fd/log.txt")"
}
[IO.File]::WriteAllText($e, ''); & $adb push $e "$fd/env.txt" 2>$null | Out-Null