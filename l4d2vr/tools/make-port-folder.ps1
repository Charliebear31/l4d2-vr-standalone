# Builds the port folder (g_mod_dir): what the APK carries besides its code, laid out like the
# game folder. On the Quest it is unpacked from the APK's assets; on PC it is E:\l4d2vr\port.
#   d3d9.dll, vr\..., left4dead2\...   L4D2VR 1.1.8 from l4d2vr\modzip (not openvr_api.dll: the
#                                      host is the OpenVR runtime; not manifest/updatelog)
#   sys\ucrtbase.dll, vcruntime140.dll, msvcp140.dll   the mod's 32-bit runtime (translated too)
# usage: make-port-folder.ps1 [-Out E:\l4d2vr\port]
param([string]$Out = '')
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\paths.ps1"
if (-not $Out) { $Out = "$L4Work\port" }
$here = "$L4Root\l4d2vr"
if (-not $Out -or $Out.Length -lt 6) { throw "bad output folder '$Out'" }
New-Item -ItemType Directory -Force $Out, "$Out\sys" | Out-Null
Copy-Item "$here\modzip\d3d9.dll" $Out -Force
foreach ($d in 'vr', 'left4dead2') { Copy-Item "$here\modzip\$d" $Out -Recurse -Force }
# The exact files the code was translated from (translate.ps1 keeps them), not Windows' current ones: a Windows update
# replaced them on 2026-12-25 and the app crashed at start ("not a translated function").
foreach ($f in 'ucrtbase', 'vcruntime140', 'msvcp140') { Copy-Item "$L4Work\in\$f\$f.dll" "$Out\sys\$f.dll" -Force }
$n = (Get-ChildItem $Out -Recurse -File | Measure-Object Length -Sum)
"port folder $Out : $($n.Count) files, $([math]::Round($n.Sum / 1MB, 1)) MB"
