# Presses controls by itself in c1m1 (L4D2_TEST_PADS, vr_xr_android.c) and takes a headset picture after
# each press: E:\l4d2vr\padtest\sheet.png. Only when nobody wears the headset. -Pads "<eye submits>:<control>:<held> ..."
# -Lines: extra env.txt lines. -Map '' starts in the main menu.
param([string]$Pads = '900:RS:8 1000:RT:8 1100:LG:60 1240:LT:40 1340:A:10 1440:RG:60 1580:X:60 1720:RU:10 1840:RD:10 1960:RR:50 2090:LU:70 2240:B:10 2340:Y:8',
      [string]$Map = 'c1m1_hotel', [string[]]$Lines = @(), [string]$ExtraArgs = '', [int]$Seconds = 330, [int]$DelayMs = 350, [string]$Out = 'E:\l4d2vr\padtest')
$adb = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk = 'com.l4d2vrport.left4dead2vr'; $fd = "/sdcard/Android/data/$pk/files"
New-Item -ItemType Directory -Force $Out | Out-Null
function Save-Shot([string]$n) { & $adb shell screencap -p /sdcard/l4d2shot.png; & $adb pull /sdcard/l4d2shot.png "$Out\$n.png" 2>$null | Out-Null }
if ((& $adb shell "dumpsys vrpowermanager | grep '^State'") -match 'HEADSET_MOUNTED') { throw 'headset in use' }
$want = ($Pads -split ' ').Count; $files = @()
& $adb shell am force-stop $pk
$m = if ($Map) { "+map $Map" } else { '' }
$e = "$Out\env.txt"; [IO.File]::WriteAllText($e, ((@("L4D2_ARGS=-condebug $ExtraArgs $m", "L4D2_TEST_PADS=$Pads") + $Lines) -join "`n") + "`n")
& $adb push $e "$fd/env.txt" 2>$null | Out-Null
& $adb shell "rm -f $fd/User/left4dead2/console.log"
& $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 4; & $adb shell input keyevent KEYCODE_WAKEUP
& $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
$seen = 0; $t0 = Get-Date; $base = 0; $hung = 0
while (((Get-Date) - $t0).TotalSeconds -lt $Seconds -and $seen -lt $want) {
  & $adb shell input keyevent KEYCODE_WAKEUP
  if (-not $base -and (& $adb shell "grep 'frames:' $fd/log.txt | tail -1") -match ' (\d+) eye submits' -and [int]$Matches[1] -gt 700) { Save-Shot '00_before'; $files += '00_before'; $base = 1 }
  $l = @(& $adb shell "grep -E 'test: [A-Z]+ at' $fd/log.txt")
  if ($l.Count -gt $seen) { $seen = $l.Count; $n = '{0:00}_{1}' -f $seen, ($l[-1] -replace '.*test: ([A-Z]+) at.*', '$1'); Start-Sleep -Milliseconds $DelayMs; Save-Shot $n; $files += $n }
  else { Start-Sleep -Milliseconds 300; if ((& $adb shell "grep -c 'no frame for 60 s' $fd/log.txt") -match '^[1-9]') { $hung = 1; break } }
}
[IO.File]::WriteAllText($e, ''); & $adb push $e "$fd/env.txt" 2>$null | Out-Null; & $adb shell rm -f /sdcard/l4d2shot.png
"$seen of $want presses in $([int]((Get-Date)-$t0).TotalSeconds) s" + $(if ($hung) { ' - GAME FROZE' })
& $adb shell "grep -E 'test: ' $fd/log.txt | tail -80; grep -iE 'FATAL|CRASH|session state' $fd/log.txt | tail -12"
Add-Type -AssemblyName System.Drawing
$rows = [Math]::Max(1, [Math]::Ceiling($files.Count / 5)); $w = New-Object Drawing.Bitmap 2000, ($rows * 410); $g = [Drawing.Graphics]::FromImage($w); $font = New-Object Drawing.Font 'Arial', 16; $i = 0
foreach ($n in $files) {
  try { $b = [Drawing.Bitmap]::FromFile("$Out\$n.png") } catch { "no picture for $n"; continue }
  $x = ($i % 5) * 400; $y = [int][Math]::Floor($i / 5) * 410
  $g.DrawImage($b, (New-Object Drawing.Rectangle $x, $y, 396, 406), (New-Object Drawing.Rectangle 0, 0, ([int]($b.Width / 2)), $b.Height), 'Pixel')
  $g.DrawString($n, $font, [Drawing.Brushes]::Yellow, ($x + 6), ($y + 4)); $b.Dispose(); $i++
}
$w.Save("$Out\sheet.png"); $g.Dispose(); $w.Dispose()
