# Live view of the headset's game log: everything except the noisy lines, plus fps from the
# "frames:" counters. Ctrl-C to stop. Usage: .\tools\quest-watch.ps1
$adb = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"
$pk = 'com.l4d2vrport.left4dead2vr'
$log = "/sdcard/Android/data/$pk/files/log.txt"
$noise = 'registry:|hooks: trampoline|TrackingUtils\]\[WARNING|^thread \d+ \(start|LoadLibrary\(|GetProcAddress'
$last = $null
Write-Host "watching $log on the headset (Ctrl-C stops)" -ForegroundColor Cyan
& $adb shell "tail -n 40 -F $log" | ForEach-Object {
    $l = $_
    if ($l -match $noise) { return }
    $ts = (Get-Date).ToString('HH:mm:ss')
    if ($l -match '^frames: (\d+) presented, \d+ VR pose waits, (\d+) eye submits, (\d+) overlay') {
        $now = Get-Date; $eyes = [int]$Matches[2]; $pres = [int]$Matches[1]
        if ($last -and $eyes -ge $last.e -and ($now - $last.t).TotalSeconds -gt 2) {   # backlog lines arrive at once
            $dt = ($now - $last.t).TotalSeconds
            $fps = if ($eyes -gt $last.e) { ($eyes - $last.e) / 2 / $dt } else { ($pres - $last.p) / $dt }   # two eye images per game frame
            $what = if ($eyes -gt $last.e) { 'in game' } else { 'menu/loading' }
            Write-Host ("{0}  {1,5:N1} fps  ({2}, overlays {3})" -f $ts, $fps, $what, $Matches[3]) -ForegroundColor Green
        }
        $last = @{ t = $now; e = $eyes; p = $pres }
        return
    }
    $c = if ($l -match 'CRASH|error|fail|Error|FAIL') { 'Red' } elseif ($l -match '^xr:|^xinput|map|Map|Loading|loading') { 'Yellow' } else { 'Gray' }
    Write-Host "$ts  $l" -ForegroundColor $c
}
