# Builds the Quest APK: libl4d2vr.so (tools\build.ps1 -Target a64) + the OpenXR loader + the mod's
# files as assets (port/..., from tools\make-port-folder.ps1). No Java code (NativeActivity).
# Output: E:\l4d2vr\build-a64\l4d2vr-quest.apk   install: adb install -r <apk>
# The base game is not in the APK: tools\push-quest.ps1 copies it to /sdcard/L4D2VR.
# usage: build-quest.ps1 [-Opt -O2] [-KeepGoing] [-NoLib] [-Pgo gen|<profdata>|none] [-Dir <build folder>]
# PGO is on by default when E:\l4d2vr\pgo\l4d2.profdata exists (tools\quest-pgo.ps1 makes it; ~5% more fps)
param([string]$Opt = '-O2', [switch]$DualCore, [switch]$KeepGoing, [switch]$NoLib, [string]$Pgo = '', [string]$Dir = '', [int]$Trade = 0)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\paths.ps1"
if (-not $Dir) { $Dir = "$L4Work\build-a64" }
$root = $L4Root
$here = "$root\l4d2vr"
$sdk  = "$root\buildtools\android-sdk"
$bt   = "$sdk\build-tools\36.1.0"
$oxr  = "$sdk\openxr\1.1.65"
$dir  = $Dir
if (-not $Pgo -and (Test-Path "$L4Work\pgo\l4d2.profdata")) { $Pgo = "$L4Work\pgo\l4d2.profdata" }
if ($Pgo -eq 'none') { $Pgo = '' }
if ($Pgo) { "PGO: $Pgo" }
function Remove-BuildPath([string]$p) {   # only inside the build folder
  if ($p -and $p.StartsWith("$dir\", [StringComparison]::OrdinalIgnoreCase) -and (Test-Path -LiteralPath $p)) { Remove-Item -LiteralPath $p -Recurse -Force }
}
New-Item -ItemType Directory -Force "$here\host\openxr" | Out-Null
Copy-Item "$oxr\prefab\modules\headers\include\openxr\*.h" "$here\host\openxr\" -Force
# -Fast: no FGM_WHERE watch/trace hooks (PC run 42: 4.5x the frame rate of the hooked -O1 build)
if (-not $NoLib) { & "$here\tools\build.ps1" -Target a64 -Opt $Opt -Fast -BuildDir $dir -KeepGoing:$KeepGoing -Pgo $Pgo }
if (-not (Test-Path "$dir\libl4d2vr.so")) { throw 'no libl4d2vr.so' }

# ---- assets: the mod files (port/) and their list
$assets = "$dir\assets"
Remove-BuildPath $assets
& "$here\tools\make-port-folder.ps1" -Out "$assets\port"
$list = Get-ChildItem "$assets\port" -Recurse -File | ForEach-Object { $_.FullName.Substring("$assets\port\".Length) -replace '\\', '/' }
# the app unpacks again only when this list changes, so it ends in a fingerprint of the contents (a line starting with
# '/' is skipped by the unpacker)
$stamp = (Get-ChildItem "$assets\port" -Recurse -File | Sort-Object FullName | ForEach-Object { (Get-FileHash -Algorithm MD5 -LiteralPath $_.FullName).Hash }) -join ''
$md5 = [BitConverter]::ToString([Security.Cryptography.MD5]::Create().ComputeHash([Text.Encoding]::ASCII.GetBytes($stamp))) -replace '-', ''
[IO.File]::WriteAllText("$assets\port-files.txt", (($list | Sort-Object) -join "`n") + "`n//contents $md5`n")
# Horizon OS loading screen (com.oculus.ossplash): the "VR STANDALONE" logo, art\vr_splash.png
Copy-Item "$here\art\vr_splash.png" "$assets\vr_splash.png"
# the same logo as raw RGBA for the in-app loading screen (vr_xr_android.c splash_load)
Add-Type -AssemblyName System.Drawing
function Write-Rgba($bmp, [string]$out) {   # u32 width, u32 height, RGBA rows
  $bd = $bmp.LockBits((New-Object Drawing.Rectangle 0, 0, $bmp.Width, $bmp.Height), 'ReadOnly', 'Format32bppArgb')
  $px = New-Object byte[] ($bmp.Width * $bmp.Height * 4)
  for ($y = 0; $y -lt $bmp.Height; $y++) { [Runtime.InteropServices.Marshal]::Copy([IntPtr]($bd.Scan0.ToInt64() + $y * $bd.Stride), $px, $y * $bmp.Width * 4, $bmp.Width * 4) }
  $bmp.UnlockBits($bd)
  for ($i = 0; $i -lt $px.Length; $i += 4) { $b0 = $px[$i]; $px[$i] = $px[$i + 2]; $px[$i + 2] = $b0 }   # BGRA -> RGBA
  [IO.File]::WriteAllBytes($out, [byte[]]([BitConverter]::GetBytes([uint32]$bmp.Width) + [BitConverter]::GetBytes([uint32]$bmp.Height) + $px))
}
$bmp = [Drawing.Bitmap]::FromFile("$here\art\vr_splash.png")
Write-Rgba $bmp "$assets\splash.rgba"
# the same size of panel for "no game yet" (main_android.c first_start): logo + what to copy where
$su = New-Object Drawing.Bitmap 1280, 800, ([Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [Drawing.Graphics]::FromImage($su); $g.TextRenderingHint = 'AntiAlias'; $g.InterpolationMode = 'HighQualityBicubic'
$g.Clear([Drawing.Color]::FromArgb(255, 14, 14, 16))
$lh = [int](1100 * $bmp.Height / $bmp.Width); if ($lh -gt 250) { $lh = 250 }; $lw = [int]($lh * $bmp.Width / $bmp.Height)
$g.DrawImage($bmp, [int]((1280 - $lw) / 2), 24, $lw, $lh)
$white = [Drawing.Brushes]::White; $green = New-Object Drawing.SolidBrush ([Drawing.Color]::FromArgb(255, 150, 215, 90))
$fb = New-Object Drawing.Font 'Segoe UI', 34, ([Drawing.FontStyle]::Bold), ([Drawing.GraphicsUnit]::Pixel)
$fn = New-Object Drawing.Font 'Segoe UI', 30, ([Drawing.FontStyle]::Regular), ([Drawing.GraphicsUnit]::Pixel)
$y = 300
foreach ($l in @(@($fb, $white, 'Your Left 4 Dead 2 files are not on the headset yet'),
                 @($fn, $white, '1.  If asked, allow "All files access" for this app.'),
                 @($fn, $white, '2.  Connect the headset to your PC and copy everything inside'),
                 @($fn, $green, '      steamapps\common\Left 4 Dead 2'),
                 @($fn, $white, '      into   Quest 2\Internal shared storage\L4D2VR'),
                 @($fn, $white, '3.  Steam mods (.vpk files) go into   L4D2VR\left4dead2\addons'),
                 @($fb, $white, 'Then close this app and start it again.'))) {
  if ($l[2] -like 'Then*') { $y += 16 }
  $g.DrawString($l[2], $l[0], $l[1], 90, $y); $y += 60
}
$g.Dispose(); Write-Rgba $su "$assets\setup.rgba"; $su.Save("$dir\setup-preview.png"); $su.Dispose()
$bmp.Dispose()

# ---- manifest
$man = "$dir\AndroidManifest.xml"
[IO.File]::WriteAllText($man, @'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="com.l4d2vrport.left4dead2vr" android:versionCode="1" android:versionName="0.1">
  <uses-sdk android:minSdkVersion="29" android:targetSdkVersion="32" />
  <uses-feature android:name="android.hardware.vulkan.level" android:version="1" android:required="true" />
  <uses-feature android:name="android.hardware.vr.headtracking" android:required="true" android:version="1" />
  <!-- hands allowed: without this Horizon OS blocks the launch with "controllers required"
       while the controllers sleep (2026-12-16 first headset launch) -->
  <uses-feature android:name="oculus.software.handtracking" android:required="false" />
  <uses-permission android:name="com.oculus.permission.HAND_TRACKING" />
  <uses-permission android:name="android.permission.READ_EXTERNAL_STORAGE" />
  <uses-permission android:name="android.permission.WRITE_EXTERNAL_STORAGE" />
  <uses-permission android:name="android.permission.MANAGE_EXTERNAL_STORAGE" />
  <!-- joining LAN / dedicated servers (host/net_real.c) -->
  <uses-permission android:name="android.permission.INTERNET" />
  <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE" />
  <uses-permission android:name="org.khronos.openxr.permission.OPENXR" />
  <uses-permission android:name="org.khronos.openxr.permission.OPENXR_SYSTEM" />
  <queries>
    <provider android:authorities="org.khronos.openxr.runtime_broker;org.khronos.openxr.system_runtime_broker" />
    <intent><action android:name="org.khronos.openxr.OpenXRRuntimeService" /></intent>
    <intent><action android:name="org.khronos.openxr.OpenXRApiLayerService" /></intent>
  </queries>
  <!-- allowNativeHeapPointerTagging off: tagged malloc pointers (b400...) are not what the
       translated x86 code's host side expects -->
  <application android:label="Left 4 Dead 2 VR" android:hasCode="false" android:requestLegacyExternalStorage="true"
      android:extractNativeLibs="true" android:allowNativeHeapPointerTagging="false" android:largeHeap="true">
    <profileable android:shell="true" />
    <meta-data android:name="com.oculus.supportedDevices" android:value="quest2|questpro|quest3|quest3s" />
    <meta-data android:name="com.oculus.ossplash" android:value="true" />
<!--DUALCORE-->
    <meta-data android:name="com.oculus.ossplash.background" android:value="black" />
    <activity android:name="android.app.NativeActivity" android:exported="true" android:launchMode="singleTask"
        android:resizeableActivity="false" android:screenOrientation="landscape"
        android:configChanges="orientation|screenSize|keyboard|keyboardHidden|navigation|uiMode|density">
      <meta-data android:name="android.app.lib_name" android:value="l4d2vr" />
      <intent-filter>
        <action android:name="android.intent.action.MAIN" />
        <category android:name="android.intent.category.LAUNCHER" />
        <category android:name="com.oculus.intent.category.VR" />
        <category android:name="org.khronos.openxr.intent.category.IMMERSIVE_HMD" />
      </intent-filter>
    </activity>
  </application>
</manifest>
'@.Replace('<!--DUALCORE-->', ($(if ($DualCore) { '<meta-data android:name="com.oculus.dualcorecpuset" android:value="true" />' } else { '' }) +
    $(if ($Trade) { "<meta-data android:name=`"com.oculus.trade_cpu_for_gpu_amount`" android:value=`"$Trade`" />" } else { '' }))))

# ---- package, align, sign
$unsigned = "$dir\l4d2vr-unsigned.apk"; $aligned = "$dir\l4d2vr-aligned.apk"; $apk = "$dir\l4d2vr-quest.apk"
foreach ($p in $unsigned, $aligned) { Remove-BuildPath $p }
# assets are added with jar below: aapt2 -A on Windows stores "assets/port\d3d9.dll" (backslashes),
# which AAssetManager never finds (first headset run: every mod file "missing asset")
& "$bt\aapt2.exe" link -o $unsigned --manifest $man -I "$sdk\platforms\android-34\android.jar"
if ($LASTEXITCODE -ne 0) { throw 'aapt2 link failed' }
New-Item -ItemType Directory -Force "$dir\lib\arm64-v8a" | Out-Null
Copy-Item "$dir\libl4d2vr.so" "$dir\lib\arm64-v8a\libl4d2vr.so" -Force
Copy-Item -LiteralPath "$oxr\jni\arm64-v8a\libopenxr_loader.so" -Destination "$dir\lib\arm64-v8a\libopenxr_loader.so" -Force
Push-Location $dir
& "$root\buildtools\jdk\bin\jar.exe" uf $unsigned lib/arm64-v8a/libl4d2vr.so lib/arm64-v8a/libopenxr_loader.so assets
$jr = $LASTEXITCODE
Pop-Location
if ($jr -ne 0) { throw 'adding the native libraries failed' }
& "$bt\zipalign.exe" -f -p 4 $unsigned $aligned
if ($LASTEXITCODE -ne 0) { throw 'zipalign failed' }
$ks = "$L4Work\l4d2vr-debug.keystore"
if (-not (Test-Path $ks)) {
  $ErrorActionPreference = 'Continue'   # keytool reports progress on stderr
  & "$root\buildtools\jdk\bin\keytool.exe" -genkeypair -keystore $ks -storepass android -keypass android -alias l4d2vr `
    -keyalg RSA -keysize 2048 -validity 10000 -dname 'CN=l4d2vr port debug' 2>&1 | Out-Null
  $ErrorActionPreference = 'Stop'
  if (-not (Test-Path $ks)) { throw 'keytool failed' }
}
$env:JAVA_HOME = "$root\buildtools\jdk"
& "$bt\apksigner.bat" sign --ks $ks --ks-pass pass:android --key-pass pass:android --out $apk $aligned
if ($LASTEXITCODE -ne 0) { throw 'apksigner failed' }
"built $apk ($([math]::Round((Get-Item $apk).Length / 1MB, 1)) MB)"
