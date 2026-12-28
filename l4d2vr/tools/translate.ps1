# Translates every guest binary in dll-bases.txt (game exe + DLLs + the bundled L4D2VR d3d9.dll)
# to C with fgm's 32-bit pipeline: Ghidra import of a copy (analyzeHeadless breaks on "(x86)"),
# rebase to the binary's guest slot, analysis, fgm's repair scripts, p-code export, pc2c.py.
# Output per binary: E:\l4d2vr\bin\<name>\ (Ghidra project, funcs.tsv, pcode\) and gen\ (C),
# function table gt_<name>. Reads the game folder only (copies go to E:\l4d2vr\in).
# usage: translate.ps1 [-Only engine,client] [-KeepProject] [-SkipGen] [-AddEntries] [-Work <folder with bin\ in\>] [-Entries <folder>]
# -Work/-Entries: a second work folder, e.g. for a Steam update, next to the one in use
# -AddEntries: keep the analysed project, add the entries in entries\<name>.txt
# (tools\find-orphan-entries.py), run the repair scripts again, export and translate
param([string[]]$Only = @(), [switch]$KeepProject, [switch]$SkipGen, [switch]$AddEntries, [string]$Work = '', [string]$Entries = '')
$ErrorActionPreference = 'Continue'   # Windows PowerShell 5.1 turns Ghidra's stderr into errors
. "$PSScriptRoot\paths.ps1"
if (-not $Work) { $Work = $L4Work }
$root = $L4Root
$here = "$root\l4d2vr"
$game = $L4Game
$env:JAVA_HOME = "$root\buildtools\jdk"
$ram = [int]((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB)
$env:GHIDRA_HEADLESS_MAXMEM = "$([Math]::Max(3, [Math]::Min(8, [int]($ram / 2))))G"
$gh = "$root\buildtools\ghidra\support\analyzeHeadless.bat"
$py = $L4Python
if (-not $Entries) { $Entries = "$here\entries" }
$sp = "$Work\scripts"   # one folder: analyzeHeadless.bat splits -scriptPath at ';'
New-Item -ItemType Directory -Force $sp, "$Work\in" | Out-Null
Copy-Item "$root\fgm\tools\ghidra\*.java" $sp -Force
if (Test-Path "$here\tools\ghidra") { Copy-Item "$here\tools\ghidra\*.java" $sp -Force }

function Log-Lines($path, $pattern) {
  if (Test-Path $path) {
    Select-String -Path $path -Pattern $pattern | Select-Object -Last 3 |
      ForEach-Object { '   ' + ($_.Line -replace 'INFO  ', '' -replace ' \(GhidraScript\)\s*$', '') }
  }
}

foreach ($line in Get-Content "$here\dll-bases.txt") {
  $line = ($line -split '#')[0].Trim()
  if (-not $line) { continue }
  $name, $base, $rel = $line -split '\s+', 3
  if ($Only.Count -and $Only -notcontains $name) { continue }
  if ($name -notmatch '^[a-z0-9_]+$') { throw "bad name $name" }
  $src = if ($rel -like 'MOD:*') { "$here\modzip\$($rel.Substring(4))" }
         elseif ($rel -like 'SYS:*') { "$env:SystemRoot\SysWOW64\$($rel.Substring(4))" }
         else { Join-Path $game $rel }
  $file = Split-Path $src -Leaf
  $out = "$Work\bin\$name"
  $proj = "$out\ghidra"
  New-Item -ItemType Directory -Force $proj, "$out\pcode", "$Work\in\$name" | Out-Null
  $in = "$Work\in\$name\$file"
  Copy-Item -LiteralPath $src -Destination $in -Force
  $t0 = Get-Date
  "== $name ($file) at $base"
  $ent = "$Entries\$name.txt"
  if ($AddEntries -and (Test-Path "$proj\$name.gpr")) {
    foreach ($s in 'FixTables.java', 'AddEntries.java', 'FixCallTargets.java', 'FixConflicts.java', 'FixCallTargets.java') {
      $sa = @(); if ($s -eq 'AddEntries.java' -and (Test-Path $ent)) { $sa = @($ent) }
      & $gh $proj $name -process $file -noanalysis -scriptPath $sp -postScript "$sp\$s" @sa *> "$out\$s.log"
      Log-Lines "$out\$s.log" "$s>|SCRIPT ERROR"
    }
  }
  elseif (-not $KeepProject -or -not (Test-Path "$proj\$name.gpr")) {
    & $gh $proj $name -import $in -overwrite -max-cpu 8 *> "$out\analyze.log"
    Log-Lines "$out\analyze.log" 'Total Time|SCRIPT ERROR|Exception'
    if ($base -ne '00400000') {
      # rebase after analysis (a rebase in a pre-script did not survive the import in fgm)
      & $gh $proj $name -process $file -noanalysis -scriptPath $sp -postScript "$sp\Rebase.java" $base *> "$out\rebase.log"
      Log-Lines "$out\rebase.log" 'Rebase.java>|SCRIPT ERROR'
    }
    foreach ($s in 'RecoverFuncs.java', 'FixTables.java', 'AddEntries.java', 'FixCallTargets.java', 'FixConflicts.java', 'FixCallTargets.java') {
      $sa = @(); if ($s -eq 'AddEntries.java' -and (Test-Path $ent)) { $sa = @($ent) }
      & $gh $proj $name -process $file -noanalysis -scriptPath $sp -postScript "$sp\$s" @sa *> "$out\$s.log"
      Log-Lines "$out\$s.log" "$s>|SCRIPT ERROR"
    }
  }
  & $gh $proj $name -process $file -noanalysis -readOnly -scriptPath $sp -postScript "$sp\ExportFuncs.java" $out -postScript "$sp\DumpUnresolved.java" $out -postScript "$sp\ExportPcode.java" "$out\pcode" *> "$out\export.log"
  Log-Lines "$out\export.log" 'functions=|SCRIPT ERROR'
  if (-not (Test-Path "$out\funcs.tsv")) { "   no funcs.tsv, skipped"; continue }
  $first = (Get-Content "$out\funcs.tsv" | Select-Object -Skip 1 -First 1) -split "`t"
  if ([Convert]::ToUInt32($first[0], 16) -lt [Convert]::ToUInt32($base, 16)) { "   program is not at base $base (first function $($first[0])), skipped"; continue }
  if (-not $SkipGen) {
    $reloc = if ($base -ne '00400000') { @('--reloc', $in, $base) } else { @() }
    # --hookable: the mod's MinHook detours (host\hooks.c); patched\<name>.txt: immediates the
    # mod rewrites at run time (tools\find-code-patches.py makes it from a run log)
    if (Test-Path "$here\patched\$name.txt") { $reloc += @('--patched', "$here\patched\$name.txt") }
    & $py -I "$root\fgm\tools\pc2c.py" "$out\pcode" "$out\funcs.tsv" "$out\indirect.tsv" "$out\gen" --table "gt_$name" --hookable --lean @reloc *> "$out\pc2c.log"
    Get-Content "$out\pc2c.log" -Tail 2 | ForEach-Object { "   $_" }
  }
  "   $([int]((Get-Date) - $t0).TotalSeconds) s"
}
