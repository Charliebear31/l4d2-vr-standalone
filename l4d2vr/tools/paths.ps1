# Where the build scripts find things. Dot-sourced; convert.ps1 sets the environment variables.
$L4Root = Split-Path (Split-Path $PSScriptRoot)
$L4Work = if ($env:L4D2_WORK) { $env:L4D2_WORK } else { "$L4Root\work" }
$L4Game = if ($env:L4D2_GAME) { $env:L4D2_GAME } else { 'C:\Program Files (x86)\Steam\steamapps\common\Left 4 Dead 2' }
$L4Python = "$L4Root\buildtools\python\python.exe"
if (-not (Test-Path $L4Python)) { $L4Python = "$L4Root\buildtools\msys64\ucrt64\bin\python.exe" }
$L4Vulkan = "$L4Root\buildtools\vulkan-headers\include"
if (-not (Test-Path $L4Vulkan)) { $L4Vulkan = "$L4Root\l4d2vr\modsrc\dxvk_new\include\vulkan\include" }
