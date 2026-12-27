# Boots the headset game into c1m1 with extra command-line args, waits until it plays and settles,
# then measures 30 s: game frames/s (eye submits / 2) and VrApi's GPU ms per frame + clocks.
# env.txt is cleared again after. usage: .\tools\quest-gpu-test.ps1 -Extra "-w 1280 -h 720"
param([string]$Extra = '', [string[]]$EnvLines = @(), [int]$Settle = 20, [int]$Window = 30, [int]$Prof = 1)
$adb = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"
$pk = 'com.l4d2vrport.left4dead2vr'; $fd = "/sdcard/Android/data/$pk/files"
$envf = Join-Path $env:TEMP 'l4d2vr-env.txt'
function Get-Eyes { $l = & $adb shell "grep 'frames:' $fd/log.txt | tail -1"; if ($l -match '(\d+) eye submits') { [int]$Matches[1] } else { 0 } }
& $adb shell am force-stop $pk
[IO.File]::WriteAllText($envf, (@("L4D2_ARGS=+map c1m1_hotel $Extra", "L4D2_GPUPROF=$Prof") + $EnvLines -join "`n") + "`n"); & $adb push $envf "$fd/env.txt" 2>$null | Out-Null
& $adb shell input keyevent KEYCODE_WAKEUP
& $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
Start-Sleep 15
for ($i = 0; $i -lt 60; $i++) { & $adb shell input keyevent KEYCODE_WAKEUP; if ((Get-Eyes) -ge 100) { break }; Start-Sleep 4 }
[IO.File]::WriteAllText($envf, ''); & $adb push $envf "$fd/env.txt" 2>$null | Out-Null
for ($i = 0; $i -lt $Settle; $i += 4) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 4 }
& $adb logcat -c
$e0 = Get-Eyes; $t0 = Get-Date
for ($i = 0; $i -lt $Window; $i += 4) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 4 }
$e1 = Get-Eyes; $t1 = Get-Date
$app = @(); $clk = '?'
foreach ($s in (& $adb logcat -d -s VrApi:I | Select-String 'FPS=')) {
    if ($s -match ',App=(\d{1,3}\.\d+)ms') { $app += [double]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture) }
    if ($s -match 'CPU4/GPU=[^,]+,([^,]+),') { $clk = $Matches[1] }
}
$fps = ($e1 - $e0) / 2 / ($t1 - $t0).TotalSeconds
& $adb shell "grep gpuprof $fd/log.txt | tail -60" | Select-String -Pattern "GPU per second" | Select-Object -Last 3 | ForEach-Object { Write-Host $_.Line }
Write-Host ("env [{4}] args [{0}]  game {1:N1} fps  GPU {2:N1} ms/frame  CPU/GPU MHz {3}" -f $Extra, $fps, ($app | Measure-Object -Average).Average, $clk, ($EnvLines -join " "))
