# Speed test with the same picture every time: c1m1, player on a fixed spot and angle, bots and director stopped,
# head fixed (L4D2_TEST_HEAD). Reports the median frame time of the 5 s windows in which the headset was awake
# (an unworn headset dozes now and then; those windows show a long "imagewait" and are left out).
# -Sets "game args|ENV=1;ENV2=2|console command;another"   -Rounds n   -Shot saves a picture per setting in E:\l4d2vr\fixbench
param([string[]]$Sets = @(''), [int]$Rounds = 1, [int]$Seconds = 32, [switch]$Shot, [string]$Counters = '')
$adb="$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk='com.l4d2vrport.left4dead2vr'; $fd="/sdcard/Android/data/$pk/files"; $u="$fd/User/left4dead2"; $o='E:\l4d2vr\fixbench'
New-Item -ItemType Directory -Force $o | Out-Null
function Test-Worn { (& $adb shell "dumpsys vrpowermanager | grep '^State'") -match 'HEADSET_MOUNTED' }
# an unworn headset dozes every 15 s and the Quest home then draws along with the game (62 instead of 46 ms): Meta's
# developer switch makes it count as worn; off again before each worn check and at the end
function Set-Awake([bool]$on) { & $adb shell am broadcast -a $(if ($on) { 'com.oculus.vrpowermanager.prox_close' } else { 'com.oculus.vrpowermanager.automation_disable' }) | Out-Null; Start-Sleep 2 }
function Get-Eyes { $l = & $adb shell "grep 'frames:' $fd/log.txt 2>/dev/null | tail -1"; if ($l -match '(\d+) eye submits') { [int]$Matches[1] } else { 0 } }
[IO.File]::WriteAllText("$o\fixbench.nut", @"
function FixBench() {
  local p = null
  while (p = Entities.FindByClassname(p, "player")) if (!IsPlayerABot(p)) {
    local s = Entities.FindByClassname(null, "info_survivor_position")
    if (s == null) s = Entities.FindByClassname(null, "info_player_start")
    p.SetOrigin(s.GetOrigin()); p.SetVelocity(Vector(0,0,0)); p.SnapEyeAngles(QAngle(0, 90, 0))
    printl("FIXBENCH at " + p.GetOrigin() + " angles " + p.EyeAngles())
  } else p.SetOrigin(Vector(0,0,-4000))
}
getroottable().FixBench <- FixBench
foreach (t in [8, 12, 16]) EntFire("worldspawn", "RunScriptCode", "FixBench()", t)
"@)
[IO.File]::WriteAllText("$o\listenserver.cfg", "sv_cheats 1`ngod 1`nsb_stop 1`nnb_stop 1`ndirector_stop`nscript_execute fixbench`n")
if ((& $adb get-state 2>$null) -ne 'device') { throw 'headset not connected' }
if (Test-Worn) { throw 'headset in use' }
& $adb shell "mkdir -p $u/scripts/vscripts"; & $adb push "$o\fixbench.nut" "$u/scripts/vscripts/fixbench.nut" 2>$null | Out-Null; & $adb push "$o\listenserver.cfg" "$u/cfg/listenserver.cfg" 2>$null | Out-Null
$all=@{}
try { $n=0; foreach ($i in 1..$Rounds) { foreach ($s in $Sets) { $n++
  Set-Awake $false; if (Test-Worn) { throw 'headset in use' }; Set-Awake $true
  $a,$e,$con=$s -split '\|',3; $el=@(); if ($e) { $el=$e -split ';' }
  [IO.File]::WriteAllText("$o\listenserver.cfg", "sv_cheats 1`ngod 1`nsb_stop 1`nnb_stop 1`ndirector_stop`nscript_execute fixbench`n$($con -replace ';',"`n")`n"); & $adb push "$o\listenserver.cfg" "$u/cfg/listenserver.cfg" 2>$null | Out-Null
  & $adb shell am force-stop $pk; & $adb shell "rm -f $fd/log.txt $u/console.log"
  [IO.File]::WriteAllText("$o\env.txt", (@("L4D2_ARGS=-condebug +map c1m1_hotel $a",'L4D2_GPUPROF=1','L4D2_TEST_HEAD=1') + $el -join "`n") + "`n"); & $adb push "$o\env.txt" "$fd/env.txt" 2>$null | Out-Null
  & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 2; & $adb shell am start -n "$pk/android.app.NativeActivity" | Out-Null
  for ($k=0; $k -lt 60 -and (Get-Eyes) -lt 700; $k++) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 4 }
  $skip=[int](& $adb shell "grep -c 'per frame' $fd/log.txt")
  for ($k=0; $k -lt $Seconds; $k+=2) { & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 2 }
  & $adb shell "logcat -d | grep -E 'VrApi.*FPS=' | tail -5" | % { if ($_ -match 'FPS=(\d+).*?GPU=(\d/\d),(\d+/\d+MHz).*?Temp=([\d.]+)C.*?TW=([\d.]+)ms,App=([\d.]+)ms') { 'CLOCK fps ' + $Matches[1] + ' level ' + $Matches[2] + ' cpu/gpu ' + $Matches[3] + ' temp ' + $Matches[4] + ' app ' + $Matches[6] + ' ms' } }
  # in-between pictures (L4D2_WARP): pictures a second the headset says it made, and refreshes a second without a new one
  $v=& $adb shell "logcat -d -v brief --pid=`$(pidof $pk) | grep VrApi | tail -70"; $sz=@($v | % { if ($_ -match ' ASW=(\d+)') { [int]$Matches[1] } } | select -Last 20 | sort); $stl=@($v | % { if ($_ -match 'FPS=\d+.*?Stale=(\d+)') { [int]$Matches[1] } } | select -Last 20 | sort)
  & $adb shell "grep 'per frame' $fd/log.txt | tail -2 | sed 's/.*per frame/WAITS/'"
  & $adb shell "grep 'steady loop:' $fd/log.txt | tail -5 | cut -c18-260"
  if ($stl) { "SHOWN asw median $(if ($sz) { $sz[[int](($sz.Count-1)/2)] } else { '-' }) (lowest $(@($sz)[0]) highest $(@($sz)[-1])), stale median $($stl[[int](($stl.Count-1)/2)])" }
  if ($Counters) { foreach ($q in 1..4) { & $adb shell input keyevent KEYCODE_WAKEUP; 'COUNT ' + ((& $adb shell "timeout 2 ovrgpuprofiler -r$Counters 2>&1 | grep ':' | head -80" | % { ($_ -replace '\s+',' ').Trim() }) -join ' ; ') } }
  if ($Shot) { foreach ($try in 1..6) { & $adb shell "screencap -p /sdcard/s.png"; & $adb pull /sdcard/s.png "$o\shot$n.png" 2>$null | Out-Null; if ((Get-Item "$o\shot$n.png").Length -gt 300000) { break }; & $adb shell input keyevent KEYCODE_WAKEUP; Start-Sleep 2 }; & $adb shell rm -f /sdcard/s.png }
  $w=& $adb shell "grep 'per frame' $fd/log.txt" | select -Skip ($skip+1) | % { if ($_ -match 'total ([\d.]+) ms; waitframe ([\d.]+) .*imagewait ([\d.]+)' -and [double]$Matches[3] -lt 1) { [double]$Matches[1] } } | sort
  $gpu=& $adb shell "grep 'GPU per second' $fd/log.txt | tail -8" | % { if ($_ -match 'gpuprof: ([\d.]+)') { [double]$Matches[1] } } | sort
  $med= if ($w) { @($w)[[int]((@($w).Count-1)/2)] } else { 0 }; if (-not $all[$s]) { $all[$s]=@() }; if ($med) { $all[$s]+=$med }
  & $adb shell "grep -E 'relax:|not valid|vkCreateGraphicsPipelines' $fd/log.txt | tail -2"; "RESULT [$s] median $med ms = $([Math]::Round(1000/[Math]::Max($med,1),1)) fps  (windows $(@($w) -join ' '))  GPU passes $(@($gpu)[-1]) ms/s  " + ((& $adb shell "grep -a FIXBENCH $u/console.log | tail -1") -replace '\s+',' ')
} } }
finally { Set-Awake $false; & $adb shell am force-stop $pk; [IO.File]::WriteAllText("$o\env.txt",''); & $adb push "$o\env.txt" "$fd/env.txt" 2>$null | Out-Null; & $adb shell "rm -f $u/cfg/listenserver.cfg $u/scripts/vscripts/fixbench.nut; rmdir $u/scripts/vscripts $u/scripts 2>/dev/null" }
'== summary'; foreach ($s in $Sets) { "[$s] " + (($all[$s] | % { "$_" }) -join ' / ') + ' ms' }; 'DONE'