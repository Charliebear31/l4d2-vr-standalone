# Runs several settings one after another on the headset once nobody wears it (90 s unworn first).
# -Sets: "game args|ENV=1;ENV2=2" per setting. Prints fps, the game thread's waits and the GPU's idle gaps.
param([string[]]$Sets, [int]$Rounds = 1, [int]$MaxWaitMin = 100, [int]$FreeSec = 90)
$adb="$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"; $pk='com.l4d2vrport.left4dead2vr'; $fd="/sdcard/Android/data/$pk/files"
function Test-Worn { (& $adb shell "dumpsys vrpowermanager | grep '^State'") -match 'HEADSET_MOUNTED' }
function Wait-Free { $t0=Get-Date; $free=0; while ($free -lt $FreeSec) { if (((Get-Date)-$t0).TotalMinutes -gt $MaxWaitMin) { throw 'headset in use' }; if (Test-Worn) { $free=0 } else { $free+=10 }; Start-Sleep 10 } }
Wait-Free
foreach ($i in 1..$Rounds) { foreach ($s in $Sets) {
  if (Test-Worn) { Wait-Free }
  $a,$e=$s -split '\|',2; $el=@(); if ($e) { $el=$e -split ';' }
  & $adb shell "rm -f $fd/User/left4dead2/console.log"
  "##### $s"; & "$PSScriptRoot\quest-gpu-test.ps1" -Extra "-condebug $a" -EnvLines $el -Prof 2 6>&1 | % { "$_" } | ? { $_ -match 'game ' } | % { "RESULT $_" }
  & $adb shell "grep -E 'game thread|copies' $fd/log.txt | tail -4; grep -E 'env for the game|robust access' $fd/log.txt"
  $gaps=& $adb shell "grep gputrace $fd/log.txt | tail -140" | % { if ($_ -match 'gap\s+([\d.]+)' -and [double]$Matches[1] -gt 2) { $Matches[1] } }; "GPU idle gaps ms: $($gaps -join ' ')"
  if (Test-Worn) { 'NOTE: somebody put the headset on during this run' }
} }
'DONE'