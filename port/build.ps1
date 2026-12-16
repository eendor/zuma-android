# Build one ARM64 app after running lift.ps1 for the matching image.
param(
    [string]$Game,
    [string]$Ndk = $env:ANDROID_NDK_HOME,
    [string]$Sdk = $env:ANDROID_HOME,
    [int]$Jobs = 8,
    [ValidateSet('zd','zr')][string]$Id = 'zd',
    [switch]$RuntimeOnly,
    [switch]$PackageVerified,
    [ValidateSet('arm64-v8a','armeabi-v7a')][string]$Abi = 'arm64-v8a'
)
$ErrorActionPreference = 'Stop'
$env:PYTHONDONTWRITEBYTECODE = '1'
$root = $PSScriptRoot
if (!$Sdk) { $Sdk = $env:ANDROID_SDK_ROOT }
if (!$Sdk) { $Sdk = Split-Path (Split-Path (Get-Command adb.exe).Source) }
if (!$Ndk) {
    $Ndk = "$Sdk\ndk\28.2.13676358"
    $localNdk = "$root\..\..\battlerealms\game\android_port\.cache\android-ndk-r28c"
    if (!(Test-Path $Ndk) -and (Test-Path $localNdk)) { $Ndk = (Resolve-Path $localNdk).Path }
}
$revenge = $Id -eq 'zr'
$work = "$root\work\$Id"
if (!$Game) { $Game = if ($revenge) { "Zuma's Revenge" } else { 'Zuma Deluxe' }
    $Game = Join-Path (Split-Path $root) $Game
}
$Game = (Get-Item -LiteralPath $Game).FullName
$v7 = $Abi -eq 'armeabi-v7a'
$out = if ($v7) { "$work\apk-armv7" } else { "$work\apk" }
$obj = if ($v7) { "$work\obj-armv7" } else { "$work\obj" }
$target = if ($v7) { 'armv7a-linux-androideabi26' } else { 'aarch64-linux-android26' }
$src = "$work\src"
$mpt = (Get-ChildItem "$root\third_party\libopenmpt-*+release" -Directory)[0].FullName
$llvm = "$Ndk\toolchains\llvm\prebuilt\windows-x86_64\bin"
$glue = "$Ndk\sources\android\native_app_glue"
$tools = "$Sdk\build-tools\35.0.0"
function Check($what) { if ($LASTEXITCODE -ne 0) { throw "$what failed" } }

New-Item -ItemType Directory -Force $obj, "$work\gen", "$out\lib\$Abi" | Out-Null

foreach ($stage in 'vert', 'frag') {
    $name = if ($stage -eq 'vert') { 'kQuadVert' } else { 'kQuadFrag' }
    & "$Ndk\shader-tools\windows-x86_64\glslc.exe" -O -mfmt=c "$root\recomp\shaders\quad.$stage" -o "$work\gen\$stage.inc"
    Check 'glslc'
    "static const uint32_t $name[] =`n$(Get-Content -Raw "$work\gen\$stage.inc");" |
        Set-Content "$work\gen\$stage.h"
}
$shaders = "#include <stdint.h>`n" + (Get-Content -Raw "$work\gen\vert.h") + (Get-Content -Raw "$work\gen\frag.h")
if (-not (Test-Path "$work\gen\zvk_shaders.h") -or (Get-Content -Raw "$work\gen\zvk_shaders.h").Trim() -ne $shaders.Trim()) {
    Set-Content "$work\gen\zvk_shaders.h" $shaders
}

if ($PackageVerified) {
    if (!$revenge -or $RuntimeOnly) { throw 'Packaging requires a verified Revenge runtime and complete assets' }
    $zip = [IO.Compression.ZipFile]::OpenRead("$work\verified-runtime.apk")
    try {
        [IO.Compression.ZipFileExtensions]::ExtractToFile($zip.GetEntry('lib/arm64-v8a/libzuma.so'), "$out\lib\arm64-v8a\libzuma.so", $true)
    } finally { $zip.Dispose() }
    $codec = "$work\modules\j2k-codec"
} else {
if (-not (Test-Path "$src\recomp_nls_data.c")) { python "$root\recomp\gen_nls.py" "$src\recomp_nls_data.c"; Check 'gen_nls' }
$dispatchArgs = @()
$importArgs = @()
$moduleArgs = @()
if ($revenge) {
    $codec = "$work\modules\j2k-codec"
    python "$root\recomp\revenge_entries.py"
    Check 'Revenge entry points'
    & "$root\lift-codec.ps1"
    $dispatchArgs = @('--module', "$codec\image.json", "$codec\src\emitted_entries.json")
    $importArgs = @('--module', "$codec\image.json", '--guest-module', 'j2k-codec.dll', '--bass', "$Game\bass.dll")
    $moduleArgs = @('--module', 'j2k-codec.dll', "$codec\image.json", "$codec\j2k-codec.dll")
}
python "$root\recomp\gen_dispatch.py" "$work\zuma.json" $src --entries "$src\emitted_entries.json" @dispatchArgs; Check 'gen_dispatch'
python "$root\recomp\gen_imports.py" "$work\zuma.json" $src --guest-module Zuma --guest-module Zuma.exe @importArgs | Out-Null; Check 'gen_imports'
python "$root\recomp\gen_modules.py" $src --exe "$work\zuma.json" --exe-file "$work\Zuma.exe" @moduleArgs; Check 'gen_modules'

$common = @("--target=$target", '-fPIC', '-ffunction-sections', '-fdata-sections')
$cflags = $common + @('-O2', '-fno-strict-aliasing', '-fwrapv', '-Wno-unused-label', '-Wno-unused-variable',
    '-Wno-unused-but-set-variable', "-I$src", "-I$root\recomp\runtime", "-I$work\gen",
    "-I$mpt", "-I$mpt\include\stb_vorbis", "-I$glue")
$cxxflags = $common + @('-O2', '-std=c++17', '-w', '-DLIBOPENMPT_BUILD', '-DMPT_WITH_MINIMP3',
    '-DMPT_WITH_STBVORBIS', '-DMPT_WITH_ZLIB', "-I$mpt", "-I$mpt\src", "-I$mpt\common", "-I$mpt\include")

$units = @()
if ($revenge) {
    $cflags += '-DZUMA_REVENGE=1'
    $units += Get-ChildItem "$codec\src\j2k_*.c" | ForEach-Object { @{ src = $_.FullName; cxx = $false; name = $_.BaseName } }
}
$units += Get-ChildItem "$src\*.c", "$root\recomp\runtime\*.c", "$root\android\main.c", "$glue\android_native_app_glue.c" |
    ForEach-Object { @{ src = $_.FullName; cxx = $false; name = $_.BaseName } }
$units += @{ src = "$mpt\include\stb_vorbis\stb_vorbis.c"; cxx = $false; name = 'stb_vorbis' }
$units += @{ src = "$mpt\include\minimp3\minimp3.c"; cxx = $false; name = 'minimp3' }
$units += Get-ChildItem "$mpt\common\*.cpp", "$mpt\sounddsp\*.cpp", "$mpt\soundlib\*.cpp",
    "$mpt\soundlib\plugins\*.cpp", "$mpt\soundlib\plugins\dmo\*.cpp", "$mpt\libopenmpt\*.cpp" |
    ForEach-Object { @{ src = $_.FullName; cxx = $true; name = "mpt_$($_.BaseName)" } }

$newestHeader = (Get-ChildItem "$root\recomp\runtime\*.h", "$work\gen\zvk_shaders.h" |
    Sort-Object LastWriteTimeUtc | Select-Object -Last 1).LastWriteTimeUtc
$pending = $units | Where-Object {
    $o = "$obj\$($_.name).o"
    if (-not (Test-Path $o)) { return $true }
    $built = (Get-Item $o).LastWriteTimeUtc
    (Get-Item $_.src).LastWriteTimeUtc -gt $built -or
        (!$_.cxx -and $newestHeader -gt $built)
}
Write-Host "compiling $(@($pending).Count) of $($units.Count) units"
$failed = $pending | ForEach-Object -ThrottleLimit $Jobs -Parallel {
    $unit = $_
    $compiler = if ($unit.cxx) { "$using:llvm\clang++.exe" } else { "$using:llvm\clang.exe" }
    $flags = if ($unit.cxx) { $using:cxxflags } else { $using:cflags }
    $o = "$using:obj\$($unit.name).o"
    $log = & $compiler @flags -c $unit.src -o $o 2>&1
    if ($LASTEXITCODE -ne 0) {
        Remove-Item $o -ErrorAction SilentlyContinue
        "== $($unit.name)`n$($log -join "`n")"
    }
}
if ($failed) { $failed | ForEach-Object { $_ }; throw 'compilation failed' }

$response = "$obj\link.rsp"
$units | ForEach-Object { '"' + "$obj\$($_.name).o".Replace('\', '/') + '"' } | Set-Content $response
$lib = "$out\lib\$Abi\libzuma.so"
& "$llvm\clang++.exe" "--target=$target" -shared -static-libstdc++ '-Wl,--gc-sections' `
    '-Wl,-Bsymbolic-functions' '-Wl,--no-undefined' '-Wl,-z,max-page-size=16384' -u zuma_create `
    "@$response" -o $lib -landroid -llog -lvulkan -laaudio -lOpenSLES -lz -lm -ldl
Check 'link'
}

# Game data: everything but the Windows-only binaries, plus the unwrapped exe.
$assets = "$out\assets"
if (Test-Path $assets) { Remove-Item -Recurse -Force $assets }
New-Item -ItemType Directory -Force "$assets\game" | Out-Null
if ($RuntimeOnly) {
    if (!$revenge) { throw 'Runtime-only builds require the installed Revenge assets' }
    'Zuma.exe' | Set-Content "$assets\files.txt"
} else {
$skip = 'Zuma.exe', 'bass.dll', 'Flash.ocx', 'drm.swf', 'drmss.jpg'
if ($revenge) { $skip += 'ZumasRevenge.exe','PopInstallStub.exe','dbghelp.dll','steam_api.dll','j2k-codec.dll','main.pak' }
$files = Get-ChildItem $Game -Recurse -File | Where-Object {
    $_.Name -notin $skip -and $_.FullName -notlike "$Game\drm\*" }
$list = foreach ($file in $files) {
    $relative = $file.FullName.Substring($Game.Length + 1)
    New-Item -ItemType Directory -Force (Split-Path "$assets\game\$relative") | Out-Null
    Copy-Item -LiteralPath $file.FullName "$assets\game\$relative"
    $relative.Replace('\', '/')
}
Copy-Item "$work\Zuma.exe" "$assets\game\Zuma.exe"
if ($revenge) {
    Copy-Item "$codec\j2k-codec.dll" "$assets\game\j2k-codec.dll"
    $list += 'j2k-codec.dll'
    $list += @(python -I "$root\tools\stage_pak.py" "$Game\main.pak" "$assets\game")
    Check 'stage PAK'
}
@($list) + 'Zuma.exe' | Set-Content "$assets\files.txt"
}

$unaligned = "$out\unaligned.apk"
$res = "$root\android\res"
$manifest = "$root\android\AndroidManifest.xml"
if ($revenge) {
    $res = "$root\android\revenge\res"
    (Get-Content $manifest -Raw).Replace('org.zuma.deluxe.recomp','org.zuma.revenge.recomp').Replace('Zuma Deluxe',"Zuma\'s Revenge") | Set-Content "$out\AndroidManifest.xml"
    $manifest = "$out\AndroidManifest.xml"
}
& "$tools\aapt2.exe" compile --dir $res -o "$out\res.zip"
Check 'aapt2 compile'
& "$tools\aapt2.exe" link "$out\res.zip" -o $unaligned --manifest $manifest `
    -I "$Sdk\platforms\android-35\android.jar"
Check 'aapt2'
Push-Location $out
& "$env:JAVA_HOME\bin\jar.exe" uf unaligned.apk lib
Check 'jar'
# Stored, not deflated: the art is already compressed and unpacks faster.
& "$env:JAVA_HOME\bin\jar.exe" --update --no-compress --file unaligned.apk assets
Pop-Location
Check 'jar'
& "$tools\zipalign.exe" -f -P 16 4 $unaligned "$out\aligned.apk"; Check 'zipalign'
$keystore = "$env:USERPROFILE\.android\debug.keystore"
if (-not (Test-Path $keystore)) {
    & "$env:JAVA_HOME\bin\keytool.exe" -genkeypair -keystore $keystore -storepass android -keypass android `
        -alias androiddebugkey -keyalg RSA -validity 10000 -dname 'CN=Android Debug,O=Android,C=US'
}
$apk = "$root\ZumaDeluxe-arm64.apk"
if ($revenge) { $apk = "$root\ZumasRevenge-arm64.apk" }
if ($v7) { $apk = $apk.Replace('-arm64.apk', '-armv7.apk') }
if ($RuntimeOnly) { $apk = "$work\runtime-test.apk" }
& "$tools\apksigner.bat" sign --ks $keystore --ks-pass pass:android --out $apk "$out\aligned.apk"; Check 'apksigner'
Write-Host ("built {0} ({1:N1} MB)" -f $apk, ((Get-Item $apk).Length / 1MB))
