# Copies the base game (only the files in required-files.txt: no mod files, nothing else from the
# Steam folder) to the headset, /sdcard/L4D2VR. adb push --sync: a second run sends only changes.
# Check first that no game is running on the headset (adb shell dumpsys activity activities |
# grep ResumedActivity) and ask before pushing while one is.
# usage: push-quest.ps1 [-Game <Left 4 Dead 2 folder>] [-Only bin,left4dead2]
param([string]$Game = 'C:\Program Files (x86)\Steam\steamapps\common\Left 4 Dead 2', [string[]]$Only = @())
$ErrorActionPreference = 'Stop'
$here = "$(Split-Path (Split-Path $PSScriptRoot))\l4d2vr"
$adb  = "$(Split-Path (Split-Path $PSScriptRoot))\buildtools\android-sdk\platform-tools\adb.exe"
$dest = '/sdcard/L4D2VR'
$devs = & $adb devices | Select-String "`tdevice$"
if (-not $devs) { throw 'no headset connected (adb devices)' }
$byDir = @{}
$absent = @()
foreach ($line in Get-Content "$here\required-files.txt") {
  if ($line.StartsWith('#') -or -not $line) { continue }
  $size, $rel = $line -split "`t", 2
  # a '..' folder step only (the game has a real file named helicopter_army_trophy..vtf)
  if (($rel -split '/') -contains '..' -or $rel.StartsWith('/')) { throw "bad path $rel" }
  $top = ($rel -split '/')[0]
  if ($Only.Count -and $Only -notcontains $top) { continue }
  # the list was made from another PC: some files (backups, settings the game writes) are not in every install,
  # and one missing file fails adb's whole batch. The app checks the files it needs when it starts.
  if (-not (Test-Path -LiteralPath (Join-Path $Game ($rel -replace '/', '\')))) { $absent += $rel; continue }
  $dir = if ($rel.Contains('/')) { $rel.Substring(0, $rel.LastIndexOf('/')) } else { '' }
  if (-not $byDir.ContainsKey($dir)) { $byDir[$dir] = New-Object System.Collections.Generic.List[string] }
  $byDir[$dir].Add($rel)
}
$n = 0; $total = ($byDir.Values | Measure-Object Count -Sum).Sum
foreach ($dir in ($byDir.Keys | Sort-Object)) {
  $remote = if ($dir) { "$dest/$dir" } else { $dest }
  & $adb shell mkdir -p "'$remote'" | Out-Null
  $files = $byDir[$dir]
  for ($i = 0; $i -lt $files.Count; $i += 64) {
    $chunk = @($files[$i..([Math]::Min($i + 63, $files.Count - 1))] | ForEach-Object { Join-Path $Game ($_ -replace '/', '\') })
    & $adb push --sync @chunk "$remote/" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "adb push failed in $dir" }
    $n += $chunk.Count
  }
  Write-Host ("{0,6}/{1} {2}" -f $n, $total, $(if ($dir) { $dir } else { '.' }))
}
& $adb shell appops set com.l4d2vrport.left4dead2vr MANAGE_EXTERNAL_STORAGE allow 2>$null | Out-Null
if ($absent.Count) { Write-Host "$($absent.Count) listed files are not in your game folder and were skipped:" -ForegroundColor Yellow; $absent | ForEach-Object { Write-Host "  $_" } }
"pushed $n files to $dest"
