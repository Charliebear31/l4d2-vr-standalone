# Runs pc2c.py again over every module's exported p-code (no Ghidra): the same arguments as
# translate.ps1 plus -Extra (for example '--x87 7,3'), several modules at a time.
# -Report: pass --x87report (check only, writes nothing). Logs: E:\l4d2vr\bin\<name>\pc2c.log
# usage: regen.ps1 [-Extra '--x87 7,3'] [-Report] [-Only engine,client] [-Jobs 6]
param([string]$Extra = '', [switch]$Report, [string[]]$Only = @(), [int]$Jobs = 6, [string]$Work = 'E:\l4d2vr')
$ErrorActionPreference = 'Stop'
$root = (Split-Path (Split-Path $PSScriptRoot))
$here = "$root\l4d2vr"
$py = "$root\buildtools\msys64\ucrt64\bin\python.exe"
$todo = @()
foreach ($line in Get-Content "$here\dll-bases.txt") {
  $line = ($line -split '#')[0].Trim()
  if (-not $line) { continue }
  $name, $base, $rel = $line -split '\s+', 3
  if ($Only.Count -and $Only -notcontains $name) { continue }
  if ($name -notmatch '^[a-z0-9_]+$') { throw "bad name $name" }
  $out = "$Work\bin\$name"
  if (-not (Test-Path "$out\pcode\pcode.txt")) { continue }
  $file = Split-Path ($rel -replace '^(MOD|SYS):', '') -Leaf
  $in = "$Work\in\$name\$file"
  $a = @("$out\pcode", "$out\funcs.tsv", "$out\indirect.tsv", "$out\gen", '--table', "gt_$name", '--hookable', '--lean')
  if ($base -ne '00400000') { $a += @('--reloc', $in, $base) }
  if (Test-Path "$here\patched\$name.txt") { $a += @('--patched', "$here\patched\$name.txt") }
  if ($Extra) { $a += ($Extra -split '\s+') }
  if ($Report) { $a += '--x87report' }
  $todo += ,@($name, $a, $(if ($Report) { "$out\x87report.log" } else { "$out\pc2c.log" }))
}
$running = @()
foreach ($t in $todo) {
  while (@($running | Where-Object { -not $_.HasExited }).Count -ge $Jobs) { Start-Sleep -Milliseconds 500 }
  $argline = ((@('-I', "$root\fgm\tools\pc2c.py") + $t[1]) | ForEach-Object { '"' + $_ + '"' }) -join ' '
  $running += Start-Process -FilePath $py -ArgumentList $argline -RedirectStandardOutput $t[2] -RedirectStandardError "$($t[2]).err" -NoNewWindow -PassThru
}
while (@($running | Where-Object { -not $_.HasExited }).Count) { Start-Sleep -Milliseconds 500 }   # WaitForExit can be denied
foreach ($t in $todo) {
  $tail = (Get-Content $t[2] -ErrorAction SilentlyContinue | Select-String '^x87:|functions=' | ForEach-Object Line) -join ' | '
  $err = (Get-Content "$($t[2]).err" -ErrorAction SilentlyContinue | Select-Object -Last 1)
  '{0,-18} {1} {2}' -f $t[0], $tail, $err
}
