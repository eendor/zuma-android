# Link the recompiled image into an arm64 executable, push it with the
# original game binary, and run the first-boot harness on a connected device.
param(
    [string]$Ndk = '.cache/android-ndk-r28c',
    [string]$Lib = 'build/recomp/librecomp.a',
    [string]$GameExe = '../Battle_Realms_F.exe',
    [string]$Serial = '',
    [string]$Remote = '/data/local/tmp/brrecomp',
    [int]$TimeoutSeconds = 0,
    # Push the game data folders beside the harness. adb --sync transfers only
    # files that changed, so this costs about a minute once and little after.
    [switch]$WithData
)

$ErrorActionPreference = 'Stop'
$clang = Join-Path $Ndk 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'
$adb = if (Test-Path 'D:/Programs/platform-tools/adb.exe') { 'D:/Programs/platform-tools/adb.exe' } else { 'adb' }
$adbArgs = if ($Serial) { @('-s', $Serial) } else { @('-t', '1') }

foreach ($path in @($clang, $Lib, $GameExe)) {
    if (-not (Test-Path $path)) { throw "missing: $path" }
}

$exe = 'build/recomp/brrecomp'
Write-Host 'linking arm64 executable'
# -rdynamic exports the fn_<address> symbols so the fault handler can name the
# recompiled function a crash happened in. Pull the host implementations in
# even when their generated weak stubs satisfy all direct references.
& $clang --target=aarch64-linux-android24 -O1 -rdynamic `
    -o $exe '-Wl,--whole-archive' $Lib '-Wl,--no-whole-archive' `
    -lm -llog -landroid -lEGL -lGLESv3 -lOpenSLES
if ($LASTEXITCODE -ne 0) { throw 'link failed' }
Write-Host ("executable: {0:N1} MB" -f ((Get-Item $exe).Length / 1MB))

Write-Host 'pushing to device'
& $adb @adbArgs shell "mkdir -p $Remote"
if ($LASTEXITCODE -ne 0) { throw "could not create $Remote" }
& $adb @adbArgs push $exe "$Remote/brrecomp" | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'could not push the ARM64 harness' }
& $adb @adbArgs push $GameExe "$Remote/Battle_Realms_F.exe" | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'could not push the guest executable' }
& $adb @adbArgs shell "chmod 755 $Remote/brrecomp"
if ($LASTEXITCODE -ne 0) { throw 'could not set the harness executable bit' }

if ($WithData) {
    $game = Split-Path -Parent (Resolve-Path $GameExe)
    $items = 'Terrain','Textures','Interface','AIProfiles','Effects','Levels',
             'Manuals','Models','Scripts','Sound','Battle Realms.xlsx','Battle_Realms.ini','steam_api.dll'
    foreach ($item in $items) {
        $source = Join-Path $game $item
        if (-not (Test-Path -LiteralPath $source)) { continue }
        Write-Host "  syncing $item"
        & $adb @adbArgs push --sync $source "$Remote/" | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "failed to push $item" }
    }
    & $adb @adbArgs shell "mkdir -p $Remote/steam_settings"
    if ($LASTEXITCODE -ne 0) { throw 'could not create steam_settings on the device' }
    $settings = Join-Path $game 'steam_settings'
    Get-ChildItem -LiteralPath $settings | Where-Object Name -ne 'configs.user.ini' | ForEach-Object {
        & $adb @adbArgs push --sync $_.FullName "$Remote/steam_settings/" | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "failed to push steam_settings/$($_.Name)" }
    }
}

Write-Host 'running on device'
$timeout = if ($TimeoutSeconds -gt 0) { "timeout $TimeoutSeconds " } else { '' }
& $adb @adbArgs shell "cd $Remote && BR_FRAME_DUMP=frame.ppm ${timeout}./brrecomp Battle_Realms_F.exe"
exit $LASTEXITCODE
