# crowd test: c1m1, player on a fixed spot, 20 standing zombies in front. Work of the main and render threads per eye pair
# (cycles and instructions, so clock speed does not matter). -Sets "label|apk|ENV=1;ENV2=2|console;console"
param([string[]]$Sets, [int]$Seconds = 25, [switch]$Shot, [switch]$Empty, [switch]$Free)   # -Free: the headset is known to be set down (kept awake by hand, so it reports worn)
$adb="$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk='com.l4d2vrport.left4dead2vr'; $fd="/sdcard/Android/data/$pk/files"; $u="$fd/User/left4dead2"; $w='E:\l4d2vr\fixbench\crowd'
New-Item -ItemType Directory -Force $w | Out-Null
function Sh([string]$c) { & $adb shell $c }
function Pairs { if ((Sh "grep 'eyes: ' $fd/log.txt | wc -l") -match '(\d+)') { [int]$Matches[1] } else { 0 } }
$k=$(if ($Free) { 3 } else { 0 }); while ($k -lt 3) { if ((Sh "dumpsys vrpowermanager | grep '^State'") -match 'MOUNTED') { $k=0; if ($n0++ -gt 20) { throw 'headset in use' } } else { $k++ }; Start-Sleep 3 }
if (Sh "pidof $pk") { throw 'game running' }
if (Sh "ls $u/cfg/listenserver.cfg 2>/dev/null") { throw 'a listenserver.cfg is there' }
[IO.File]::WriteAllText("$w\crowd.nut", @"
function CrowdPut() { local p = null
  while (p = Entities.FindByClassname(p, "player")) if (!IsPlayerABot(p)) { local s = Entities.FindByClassname(null, "info_survivor_position"); if (s == null) s = Entities.FindByClassname(null, "info_player_start")
    local o = s.GetOrigin() + Vector(0,0,8), best = -1.0, at = o, see = QAngle(0, 90, 0).Forward()
    for (local a = 0; a < 360; a += 30) for (local d = 60; d <= 600; d += 60) { local c = o + QAngle(0, a, 0).Forward() * d
      local t1 = { start = o + Vector(0,0,40), end = c + Vector(0,0,40), ignore = p, mask = 33570827 }; TraceLine(t1); if (t1.fraction < 1.0) break
      local ok = true, m = 2.0
      foreach (g in [0, 100, 300]) { local t2 = { start = c + see * g + Vector(0,0,40), end = c + see * g - Vector(0,0,60), ignore = p, mask = 33570827 }; TraceLine(t2); if (t2.fraction >= 1.0) ok = false }
      foreach (x in [-70, 0, 70]) { local e = c + Vector(x, 0, 40), t3 = { start = e, end = e + see * 500, ignore = p, mask = 33570827 }; TraceLine(t3); if (t3.fraction < m) m = t3.fraction }
      if (ok && m > best) { best = m; at = c } }
    if (!("CrowdAt" in getroottable())) { getroottable().CrowdAt <- o; getroottable().CrowdYaw <- 90; getroottable().CrowdFree <- best }
    p.SetOrigin(getroottable().CrowdAt); p.SetVelocity(Vector(0,0,0)); p.SnapEyeAngles(QAngle(0, 90, 0)) } }
function CrowdMake() { local o = getroottable().CrowdAt, y = getroottable().CrowdYaw, f = QAngle(0, y, 0).Forward(), l = QAngle(0, y + 90, 0).Forward(), n = 0
  for (local r = 0; r < $(if ($Empty) { 0 } else { 3 }); r++) for (local i = 0; i < 5; i++) { ZSpawn({ type = 0, pos = o + f * (50 + 28 * r) + l * (-76 + 38 * i) + Vector(0,0,10), ang = QAngle(0, y + 180, 0) }); n++ }
  local z = null, c = 0; while (z = Entities.FindByClassname(z, "infected")) c++; printl("CROWD asked " + n + " standing " + c + " yaw " + y + " free " + getroottable().CrowdFree) }
getroottable().CrowdPut <- CrowdPut; getroottable().CrowdMake <- CrowdMake
foreach (t in [6, 9, 14]) EntFire("worldspawn", "RunScriptCode", "CrowdPut()", t)
EntFire("worldspawn", "RunScriptCode", "CrowdMake()", 11)
"@)
Sh "mkdir -p $u/scripts/vscripts"; & $adb push "$w\crowd.nut" "$u/scripts/vscripts/crowd.nut" 2>$null | Out-Null
$last=''
try { foreach ($s in $Sets) {
  $l,$apk,$e,$con = $s -split '\|'
  if ($apk -and $apk -ne $last) { $r=& $adb install -r $apk | Select-Object -Last 1; if ($r -ne 'Success') { throw "install $apk $r" }; Sh "appops set $pk MANAGE_EXTERNAL_STORAGE allow"; $last=$apk }
  [IO.File]::WriteAllText("$w\ls.cfg", "sv_cheats 1`ngod 1`nsb_stop 1`nnb_stop 1`ndirector_stop`nscript_execute crowd`n$($con -replace ';',"`n")`n"); & $adb push "$w\ls.cfg" "$u/cfg/listenserver.cfg" 2>$null | Out-Null
  [IO.File]::WriteAllText("$w\env.txt", ((@('L4D2_ARGS=-condebug +map c1m1_hotel',$(if ($l -like 'pic*') { 'L4D2_X=1' } else { 'L4D2_TEST_HEAD=1' })) + @($e -split ';' | ? { $_ })) -join "`n") + "`n"); & $adb push "$w\env.txt" "$fd/env.txt" 2>$null | Out-Null
  Sh "rm -f $fd/log.txt $u/console.log; am broadcast -a com.oculus.vrpowermanager.prox_close; input keyevent KEYCODE_WAKEUP" | Out-Null; Start-Sleep 2; Sh "am start -n $pk/android.app.NativeActivity" | Out-Null
  $t=Get-Date; while (-not (Sh "grep -a 'CROWD asked' $u/console.log 2>/dev/null") -and ((Get-Date)-$t).TotalSeconds -lt 110) { Sh 'input keyevent KEYCODE_WAKEUP'; Start-Sleep 3 }
  Start-Sleep 9; Sh 'input keyevent KEYCODE_WAKEUP'; Start-Sleep 6
  $p=Sh "pidof $pk"; if (-not $p) { "$l DIED"; continue }
  $ids=@(Sh "for t in /proc/$p/task/*; do echo `$(cut -d' ' -f1,14 `$t/stat | tr -d '()') `$(cat `$t/stat | sed 's/.*) //' | cut -d' ' -f12); done" | % { $f=$_ -split ' '; [pscustomobject]@{ id=$f[0]; c=[long]$f[-1] } } | Sort-Object c -Descending | Select-Object -First 2 | % id)
  $a=Sh "grep 'frames:' $fd/log.txt | wc -l"
  $st=Sh "simpleperf stat -o /data/local/tmp/crowd.stat --app $pk -t $($ids -join ',') --per-thread -e cpu-cycles,instructions,L1-icache-load-misses,L1-dcache-load-misses --duration $Seconds 2>&1; cat /data/local/tmp/crowd.stat; rm -f /data/local/tmp/crowd.stat"
  $ey=@(Sh "grep 'eyes: ' $fd/log.txt | tail -4" | % { if ($_ -match 'eyes: ([\d.]+)') { [double]$Matches[1] } }); $fps=($ey | Measure-Object -Average).Average
  $st | Set-Content "$w\$l.stat"; $q=@{}; foreach ($x in $st) { if ($x -match '^\s*\S+\s+(\d+)\s+(\d+)\s+([\d,]+)\s+(\S+)') { $q["$($Matches[2]) $($Matches[4])"]=[double]($Matches[3] -replace ',','') } }
  $o="$l | pairs/s $([math]::Round($fps,1)) ($($ey -join ' '))"; foreach ($i in $ids) { $o+=" | t$i Mcyc/pair $([math]::Round($q["$i cpu-cycles"]/1e6/$Seconds/$fps,2)) Minst $([math]::Round($q["$i instructions"]/1e6/$Seconds/$fps,2)) i$ $([math]::Round($q["$i L1-icache-load-misses"]/1e3/$Seconds/$fps,0))k d$ $([math]::Round($q["$i L1-dcache-load-misses"]/1e3/$Seconds/$fps,0))k" }
  $o; if (-not $q.Count) { $st | Select-Object -First 12 }; Sh "grep -a 'CROWD asked' $u/console.log | tail -1"; "hook errors $(Sh "grep -c 'no check' $fd/log.txt")"
  if ($Shot) { Sh 'screencap -p /sdcard/s.png'; & $adb pull /sdcard/s.png "$w\$l.png" 2>$null | Out-Null; Sh 'rm -f /sdcard/s.png' }
  Sh "cat $fd/log.txt" | Set-Content "$w\$l.log" -Encoding utf8
  Sh "am force-stop $pk"; Start-Sleep 2
} }
finally { Sh "am force-stop $pk; am broadcast -a com.oculus.vrpowermanager.automation_disable; : > $fd/env.txt; rm -f $u/cfg/listenserver.cfg $u/scripts/vscripts/crowd.nut" | Out-Null }