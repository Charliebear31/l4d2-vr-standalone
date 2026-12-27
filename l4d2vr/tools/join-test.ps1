# Server join test. -Mode quest-hosts: the headset hosts c1m1 on the LAN and the PC build joins.
# Needs the headset awake and unworn. Logs: E:\l4d2vr\jointest.
param([string]$PcArgs='-condebug', [int]$Stay=25, [switch]$Shot)
$adb="$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk='com.l4d2vrport.left4dead2vr'; $fd="/sdcard/Android/data/$pk/files"; $w='E:\l4d2vr\jointest'
if ((& $adb shell "dumpsys vrpowermanager | grep '^State'") -match 'HEADSET_MOUNTED') { throw 'headset in use' }
$ip=((& $adb shell "ip -4 addr show wlan0 | grep inet") -split '\s+|/' | ? { $_ -match '^\d+\.\d+\.\d+\.\d+$' })[0]
New-Item -ItemType Directory -Force "$w\user" | Out-Null
& $adb shell am force-stop $pk
$e="$w\env.txt"; [IO.File]::WriteAllText($e,"L4D2_ARGS=-condebug +sv_lan 1 +sv_allow_lobby_connect_only 0 +map c1m1_hotel`nL4D2_NET_OPEN=1`nL4D2_STEAM_NAME=Quest`n"); & $adb push $e "$fd/env.txt" | Out-Null
& $adb shell "rm -f $fd/User/left4dead2/console.log"; & $adb shell input keyevent KEYCODE_WAKEUP; & $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
foreach ($i in 1..50) { Start-Sleep 4; & $adb shell input keyevent KEYCODE_WAKEUP; if ((& $adb shell "grep 'frames:' $fd/log.txt | tail -1") -match ' [1-9]\d* eye submits') { break } }
[IO.File]::WriteAllText($e,''); & $adb push $e "$fd/env.txt" | Out-Null
"host $ip up after $($i*4) s"
$env:L4D2_VK13_EMU='1'; $env:L4D2_USER_DIR="$w\user"; $env:L4D2_STEAM_NAME='PC'; $env:L4D2_ARGS="$PcArgs +connect ${ip}:27015"; $env:L4D2_NET_OPEN=''
$c="$w\user\left4dead2\console.log"; if (Test-Path $c) { [IO.File]::WriteAllText($c,'') }
$p=Start-Process E:\l4d2vr\build-x64-fast\l4d2vr.exe -ArgumentList '--mod','E:\l4d2vr\port','"C:\Program Files (x86)\Steam\steamapps\common\Left 4 Dead 2"' -RedirectStandardError "$w\pc.log" -PassThru
$n=0; do { Start-Sleep 5; $n++; & $adb shell input keyevent KEYCODE_WAKEUP; $l=sls "$w\pc.log" -Pattern 'frames:' | select -Last 1; $bad=(Test-Path $c) -and (sls $c -Pattern 'Connection failed|Disconnect:|rejected' -Quiet) } while (-not $p.HasExited -and -not $bad -and $l.Line -notmatch ' [1-9]\d* eye submits' -and $n -lt 70)
Start-Sleep $Stay; & $adb shell input keyevent KEYCODE_WAKEUP
if ($Shot) { & $adb shell screencap -p /sdcard/l4d2shot.png; & $adb pull /sdcard/l4d2shot.png "$w\quest.png" | Out-Null; & $adb shell rm -f /sdcard/l4d2shot.png }
"== PC after $($n*5) s"; sls "$w\pc.log" -Pattern 'net:|CRASH|frames:' | select -Last 5 | % Line
if (Test-Path $c) { gc $c | ? { $_ -notmatch 'cheat cvar|Unknown command|joy' } | select -Last 25 }
"== Quest"; & $adb shell "grep -iE 'net:|auth session|FATAL' $fd/log.txt | tail -8; grep -vE 'joy|Unknown command|cheat cvar' $fd/User/left4dead2/console.log | tail -15"
if (-not $p.HasExited) { Stop-Process -Id $p.Id -Force }