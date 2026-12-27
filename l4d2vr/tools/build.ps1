# Builds the port: every translated module in E:\l4d2vr\bin\<name>\gen + fgm's runtime
# (fgm\rt, shared with Family Guy) + l4d2vr\host.
#   -Target x64 : PC test host, E:\l4d2vr\build-x64\l4d2vr.exe
#                 run: l4d2vr.exe --mod <port folder> "<Left 4 Dead 2 folder>"
#   -Target a64 : Quest (Android arm64) shared library, E:\l4d2vr\build-a64\libl4d2vr.so
# Modules without generated code yet are left out (modules_gen.h lists them with no table).
# usage: build.ps1 [-Target x64|a64] [-Opt -O1] [-Fast] [-KeepGoing] [-BuildDir E:\l4d2vr\build-x64-b] [-Pgo gen|<x.profdata>]
#   -Pgo gen: instrumented build (counters dumped by main_android.c); -Pgo <profdata>: optimized with it
param([ValidateSet('x64','a64')][string]$Target = 'x64', [string]$Opt = '-O1', [switch]$Fast, [switch]$KeepGoing, [string]$BuildDir, [string]$Pgo = '')
$ErrorActionPreference = 'Stop'
$root  = (Split-Path (Split-Path $PSScriptRoot))
$here  = "$root\l4d2vr"
$py    = "$root\buildtools\msys64\ucrt64\bin\python.exe"
$bin   = "$root\buildtools\llvm-mingw-20261006-ucrt-x86_64\bin"
$ninja = (Get-ChildItem "$root\buildtools\ninja" -Recurse -Filter ninja.exe | Select-Object -First 1).FullName
$bdir  = if ($BuildDir) { $BuildDir } else { "E:\l4d2vr\build-$Target" + $(if ($Fast) { '-fast' } else { '' }) }
if ($Fast -and $Opt -eq '-O1') { $Opt = '-O2' }
$out   = if ($Target -eq 'a64') { "$bdir\libl4d2vr.so" } else { "$bdir\l4d2vr.exe" }
New-Item -ItemType Directory -Force $bdir | Out-Null

& $py -I "$here\tools\gen-modules.py" $here 'E:\l4d2vr\bin'
if ($LASTEXITCODE -ne 0) { throw 'gen-modules failed' }

function ConvertTo-Fwd([string]$p) { $p -replace '\\','/' }
function Esc([string]$p) { $p -replace '\\','/' -replace ':','$:' }
$where = if ($Fast) { '' } else { '-DFGM_WHERE' }
$cflags = "$Opt $where -fno-strict-aliasing -ffp-contract=off -w -I$(ConvertTo-Fwd "$root\fgm\rt") -I$(ConvertTo-Fwd "$here\host") -I$(ConvertTo-Fwd "$here\modsrc\dxvk_new\include\vulkan\include")"
if ($Target -eq 'a64') {
  $glue = "$root\buildtools\android-sdk\ndk\30.0.16248370\sources\android\native_app_glue"
  # direct calls between the translated functions (no PLT: -Bsymbolic), LSE atomics inline and
  # scheduling for the Quest 2 big cores (Kryo 585 = Cortex-A77; the A55 little cores run it too)
  $cflags += " -fPIC -fno-semantic-interposition -mcpu=cortex-a77 -I$(ConvertTo-Fwd "$root\fgm\host\compat") -I$(ConvertTo-Fwd $glue)"
  $ldflags = '-shared -Wl,--no-undefined -Wl,-Bsymbolic -u ANativeActivity_onCreate'   # native_app_glue's entry must stay exported
  # PGO marks functions .text.hot./.text.unlikely.; keep those apart so all hot code sits together (fewer i-cache/TLB misses)
  if ($env:L4D2_NOHOTGROUP -ne '1') { $ldflags += ' -Wl,-z,keep-text-section-prefix' }
  if ($env:L4D2_EXTRA_CFLAGS) { $cflags += " $env:L4D2_EXTRA_CFLAGS" }   # experiments, e.g. -fsplit-machine-functions
  $libs = '-llog -landroid -lm -ldl -laaudio'
  $cc = (ConvertTo-Fwd "$root\buildtools\android-sdk\ndk\30.0.16248370\toolchains\llvm\prebuilt\windows-x86_64\bin") + '/clang.exe --target=aarch64-linux-android29'
  # profile-guided optimization (same pixels, faster code): cold code keeps the normal -O level
  if ($Pgo -eq 'gen') { $cflags += ' -fprofile-generate -DL4D2_PGO_GEN'; $ldflags += ' -fprofile-generate' }
  elseif ($Pgo) { $cflags += " -fprofile-use=$(ConvertTo-Fwd $Pgo) -fsplit-machine-functions -mllvm -pgo-cold-func-opt=default -DL4D2_PGO_ID=$((Get-FileHash $Pgo).Hash.Substring(0,8))" }   # the id makes ninja rebuild when the profile changes
  # L4D2_LTO=1: ThinLTO, the compiler inlines hot functions across the 844 generated files (same code semantics)
  if ($env:L4D2_LTO -eq '1') { $cflags += ' -flto=thin'; $ldflags += " $Opt -flto=thin -mcpu=cortex-a77 -Wl,--thinlto-jobs=5 -Wl,--thinlto-cache-dir=$(ConvertTo-Fwd $bdir)/ltocache" + $(if ($Pgo -and $Pgo -ne 'gen') { ' -fsplit-machine-functions' } else { '' }) }
} else {
  $ldflags = '-Wl,--stack,67108864'
  $libs = '-pthread -static -luser32 -lgdi32 -lwinmm -lws2_32'
  $cc = (ConvertTo-Fwd $bin) + '/x86_64-w64-mingw32-clang.exe'
}

$sb = [Text.StringBuilder]::new()
[void]$sb.AppendLine("cc = $cc")
[void]$sb.AppendLine("cflags = $cflags")
[void]$sb.AppendLine("ldflags = $ldflags")
[void]$sb.AppendLine('rule cc')
[void]$sb.AppendLine('  command = $cc $cflags $incl -MD -MF $out.d -c $in -o $out')
[void]$sb.AppendLine('  depfile = $out.d')
[void]$sb.AppendLine('  deps = gcc')
[void]$sb.AppendLine('  description = cc $out')
[void]$sb.AppendLine('rule link')
[void]$sb.AppendLine("  command = `$cc `$ldflags @`$out.rsp $libs -o `$out")
[void]$sb.AppendLine('  rspfile = $out.rsp')
[void]$sb.AppendLine('  rspfile_content = $in')
[void]$sb.AppendLine('  description = link $out')
$objs = @()
$mods = Get-ChildItem 'E:\l4d2vr\bin' -Directory | Where-Object { Test-Path "$($_.FullName)\gen\gen_table.c" }
foreach ($m in $mods) {
  foreach ($s in (Get-ChildItem "$($m.FullName)\gen" -Filter '*.c')) {
    $o = "$bdir\$($m.Name)_$($s.BaseName).o"
    $objs += $o
    [void]$sb.AppendLine("build $(Esc $o): cc $(Esc $s.FullName)")
    [void]$sb.AppendLine("  incl = -I$(ConvertTo-Fwd "$($m.FullName)\gen")")
  }
}
$srcs = @("$root\fgm\rt\rt.c") + (Get-ChildItem "$here\host" -Filter '*.c' | ForEach-Object FullName)
if ($Target -eq 'x64') { $srcs = $srcs | Where-Object { $_ -notmatch '_android\.c$' } } else { $srcs = @($srcs | Where-Object { $_ -notmatch '_win\.c$' }) + "$glue\android_native_app_glue.c" }
foreach ($s in $srcs) {
  $o = "$bdir\host_" + [IO.Path]::GetFileNameWithoutExtension($s) + '.o'
  $objs += $o
  [void]$sb.AppendLine("build $(Esc $o): cc $(Esc $s)")
}
[void]$sb.AppendLine("build $(Esc $out): link $(($objs | ForEach-Object { Esc $_ }) -join ' ')")
[void]$sb.AppendLine("default $(Esc $out)")
[IO.File]::WriteAllText("$bdir\build.ninja", $sb.ToString())
"modules with code: $($mods.Count) ($($mods.Name -join ', '))"
if ($KeepGoing) { & $ninja -C $bdir -k 0 } else { & $ninja -C $bdir }
if ($LASTEXITCODE -ne 0) { throw 'build failed' }
"built $out"
