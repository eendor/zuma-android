param(
    [string]$Device = $env:ANDROID_SERIAL,
    [string]$Ndk = $env:ANDROID_NDK_HOME
)
$ErrorActionPreference = 'Stop'
if (!$Device) { $Device = adb get-serialno }
if (!$Ndk) { $Ndk = "$env:ANDROID_HOME\ndk\28.2.13676358" }
$root = Split-Path $PSScriptRoot
$clang = "$Ndk\toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"
foreach ($id in 'zd','zr') {
    $work = "$root\work\$id"
    if (!(Test-Path "$work\gen\zvk_shaders.h")) { throw "Build $id before testing its renderer" }
    $flags = @('--target=aarch64-linux-android26', "-I$root\recomp\runtime", "-I$work\gen", '-O2')
    if ($id -eq 'zr') { $flags += '-DZUMA_REVENGE=1' }
    & $clang @flags "$PSScriptRoot\vulkan_smoke.c" -o "$work\smoke" -lmediandk -landroid -lvulkan -llog -lm
    if ($LASTEXITCODE) { throw "Failed to compile $id renderer check" }
    $remote = "/data/local/tmp/zuma-$id-$PID"
    try {
        adb -s $Device push "$work\smoke" $remote
        if ($LASTEXITCODE) { throw 'ADB push failed' }
        adb -s $Device shell "chmod 700 $remote && $remote && $remote rgba"
        if ($LASTEXITCODE) { throw "$id renderer check failed with code $LASTEXITCODE" }
    } finally {
        adb -s $Device shell rm -f $remote
    }
}
