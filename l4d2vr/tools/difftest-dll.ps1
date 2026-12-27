# Differential test of one translated L4D2 module against the user's original DLL (fgm\test\difftest.c):
# each function runs as original x86 code and as translated C from the same seeded state, and
# registers, stack, arena and .data are compared. Reads only; the game folder is never written.
# usage: difftest-dll.ps1 -Name tier0 [-Jobs 8] [-Seeds 2]
param([Parameter(Mandatory)][string]$Name, [int]$Jobs = 8, [int]$Seeds = 2)
$ErrorActionPreference = 'Stop'
$root = (Split-Path (Split-Path $PSScriptRoot))
$here = "$root\l4d2vr"
$game = 'C:\Program Files (x86)\Steam\steamapps\common\Left 4 Dead 2'
if ($Name -notmatch '^[a-z0-9_]+$') { throw "bad name $Name" }
$line = Get-Content "$here\dll-bases.txt" | ForEach-Object { ($_ -split '#')[0].Trim() } | Where-Object { $_ -and ($_ -split '\s+')[0] -eq $Name } | Select-Object -First 1
if (-not $line) { throw "$Name is not in dll-bases.txt" }
$null, $base, $rel = $line -split '\s+', 3
$dll = if ($rel -like 'MOD:*') { "$here\modzip\$($rel.Substring(4))" }
       elseif ($rel -like 'SYS:*') { "$env:SystemRoot\SysWOW64\$($rel.Substring(4))" }
       else { (Get-ChildItem "E:\l4d2vr\in\$Name" -File | Select-Object -First 1).FullName }   # the exact file it was translated from (Steam may have updated the game)
# span: the DLL's SizeOfImage rounded up to 64 KB
$b = [IO.File]::ReadAllBytes($dll); $pe = [BitConverter]::ToInt32($b, 0x3c)
$size = [BitConverter]::ToUInt32($b, $pe + 0x50); $span = '0x{0:x}' -f (($size + 0xffff) -band 0xffff0000)
$bd = "E:\l4d2vr\build-i686-dt-$Name"
$exe = "$bd\difftest.exe"
& "$root\fgm\tools\build-gen.ps1" -Target i686 -Gen "E:\l4d2vr\bin\$Name\gen" -BuildDir $bd -Out $exe `
  -Extra "$root\fgm\test\difftest.c" -Defs "-DFGM_MOD_BASE=0x$base -DFGM_MOD_SPAN=$span -DFGM_TABLE=gt_$Name" -Libs "-static -lpthread -Wl,--image-base,0x60000000"
if (-not (Test-Path $exe)) { throw 'build failed' }
$count = (Get-Content "E:\l4d2vr\bin\$Name\funcs.tsv" | Measure-Object).Count
$per = [math]::Ceiling($count / $Jobs)
$procs = @()
for ($j = 0; $j -lt $Jobs; $j++) {
  $a = $j * $per; $z = [math]::Min($count - 1, $a + $per - 1)
  if ($a -gt $z) { break }
  $procs += Start-Process powershell -WindowStyle Hidden -PassThru -ArgumentList @(
    '-NoProfile','-ExecutionPolicy','Bypass','-File',"$root\fgm\test\run-difftest.ps1",
    '-First',$a,'-Last',$z,'-Seeds',$Seeds,'-Log',"E:\fgm\l4d2-dt-$Name-part$j.log",'-Exe',$exe,
    '-Game',"`"$dll`"")
}
$procs | Wait-Process
$all = "E:\l4d2vr\difftest-$Name.log"
$w = [IO.StreamWriter]::new($all)
for ($j = 0; $j -lt $procs.Count; $j++) {
  foreach ($l in [IO.File]::ReadLines("E:\fgm\l4d2-dt-$Name-part$j.log")) { if (-not $l.EndsWith(' BEGIN') -and -not $l.EndsWith(' ORIGINAL-RAN')) { $w.WriteLine($l) } }
}
$w.Close()
& "$root\fgm\test\summarize-difftest.ps1" -Log $all

