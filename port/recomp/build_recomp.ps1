# Compile the recompiled image and runtime into a static library for arm64-v8a.
param(
    [string]$Ndk = '.cache/android-ndk-r28c',
    [string]$Src = 'build/recomp/src',
    [string]$Obj = 'build/recomp/obj',
    [string]$Lib = 'build/recomp/librecomp.a',
    [int]$Jobs = [Environment]::ProcessorCount,
    [ValidateSet('-O0', '-O1', '-O2', '-O3', '-Os', '-Oz')]
    [string]$Opt = '-O2',
    [string]$GameExe = '../Battle_Realms_F.exe',
    # DLLs recompiled as guest code: NAME=ORIGINAL_FILE. Each is lifted into
    # build/recomp/modules/<name without .dll>/ (image.json and src/), and the
    # original file is what the device loads, identified by its CRC.
    [string[]]$Modules = @('steam_api.dll=../steam_api.dll'),
    [switch]$WithoutCampaign,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
$clang = Join-Path $Ndk 'toolchains/llvm/prebuilt/windows-x86_64/bin/clang.exe'
$ar    = Join-Path $Ndk 'toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-ar.exe'
foreach ($tool in @($clang, $ar)) {
    if (-not (Test-Path $tool)) { throw "missing toolchain component: $tool" }
}

New-Item -ItemType Directory -Force -Path $Obj | Out-Null

# Android's Unicode functions do not return Win32 CT_CTYPE1/2/3 masks.
# Build a compact lookup from the Windows host alongside the other generated C.
$nlsGenerator = Join-Path $PSScriptRoot 'gen_nls.py'
$nlsTable = Join-Path $Src 'recomp_nls_data.c'
if (-not (Test-Path $nlsTable) -or
    (Get-Item $nlsGenerator).LastWriteTimeUtc -gt (Get-Item $nlsTable).LastWriteTimeUtc) {
    & python $nlsGenerator $nlsTable
    if ($LASTEXITCODE -ne 0) { throw 'could not generate Win32 NLS masks' }
}

# The merged tables span the executable and every guest module:
#   recomp_functions.h / recomp_dispatch.c  every lifted entry and wrapper, so
#       an indirect call resolves whichever image the target lives in;
#   recomp_imports.h / _stub.c / recomp_exports.c  the union of all images'
#       imports, minus those served by a guest module;
#   recomp_modules.c  the module table and the static bindings into modules.
# They are regenerated on every build. Each generator rewrites a file only when
# its content changes, so unchanged tables keep their timestamps and nothing
# downstream recompiles.
$imageJson = Join-Path (Split-Path $Src -Parent) 'game.json'
$emittedEntries = Join-Path $Src 'emitted_entries.json'
$moduleRoot = Join-Path (Split-Path $Src -Parent) 'modules'
if (-not $WithoutCampaign) {
    $manifest = Join-Path $moduleRoot 'scripts.modules'
    if (-not (Test-Path $manifest)) {
        throw 'Campaign DLLs are not lifted. Run python -I tools/prepare_recomp_scripts.py first.'
    }
    $Modules += Get-Content -LiteralPath $manifest | ForEach-Object { "Scripts/$_" }
}
$dispatchArgs = @()
$importArgs = @()
$moduleArgs = @()
$moduleSources = @()
$exeName = [IO.Path]::GetFileNameWithoutExtension($GameExe)
$importArgs += @('--guest-module', $exeName, '--guest-module', [IO.Path]::GetFileName($GameExe))
foreach ($spec in $Modules) {
    $name, $file = $spec -split '=', 2
    if (-not $file -or -not (Test-Path $file)) { throw "guest module $name`: original file '$file' not found" }
    $dir = Join-Path $moduleRoot ([IO.Path]::GetFileNameWithoutExtension($name))
    $moduleImage = Join-Path $dir 'image.json'
    $moduleSrc = Join-Path $dir 'src'
    $moduleEntries = Join-Path $moduleSrc 'emitted_entries.json'
    foreach ($required in @($moduleImage, $moduleEntries)) {
        if (-not (Test-Path $required)) { throw "guest module $name is not lifted: missing $required" }
    }
    $dispatchArgs += @('--module', $moduleImage, $moduleEntries)
    $importArgs += @('--module', $moduleImage, '--guest-module', [IO.Path]::GetFileName($name))
    $moduleArgs += @('--module', $name, $moduleImage, $file)
    $moduleSources += Get-ChildItem -Path $moduleSrc -Filter '*.c' | ForEach-Object { $_.FullName }
}

# One argument per line keeps paths with spaces intact and avoids the Windows
# command-line length limit when the campaign is included.
function Write-ResponseFile([string]$name, [string[]]$arguments) {
    $path = Join-Path $Obj "$name.rsp"
    Set-Content -LiteralPath $path -Value $arguments -Encoding utf8NoBOM
    return "@$path"
}
$dispatchRsp = Write-ResponseFile 'dispatch' $dispatchArgs
$importsRsp = Write-ResponseFile 'imports' $importArgs
$modulesRsp = Write-ResponseFile 'modules' $moduleArgs
& python -I (Join-Path $PSScriptRoot 'gen_dispatch.py') $imageJson $Src --entries $emittedEntries $dispatchRsp
if ($LASTEXITCODE -ne 0) { throw 'could not generate the dispatch table' }
$importReport = & python -I (Join-Path $PSScriptRoot 'gen_imports.py') $imageJson $Src $importsRsp
if ($LASTEXITCODE -ne 0) { $importReport; throw 'could not generate the import tables' }
$importReport | Select-Object -First 2
& python -I (Join-Path $PSScriptRoot 'gen_modules.py') $Src --exe $imageJson --exe-file $GameExe $modulesRsp
if ($LASTEXITCODE -ne 0) { throw 'could not generate the guest module table' }

# Use -O2 for shipped lifted code; -O1 remains available for iteration.
$flags = @(
    '--target=aarch64-linux-android24'
    $Opt
    '-fno-strict-aliasing'   # the guest aliases its own memory freely
    '-fwrapv'                # guest arithmetic is defined to wrap
    '-Wno-unused-label'      # one label per guest instruction, most unused
    '-Wno-unused-variable'
    '-Wno-unused-but-set-variable'
    '-ffunction-sections'
    '-fdata-sections'
    "-I$Src"
    '-Irecomp/runtime'
)

$sources = @()
$sources += Get-ChildItem -Path $Src -Filter '*.c' | ForEach-Object { $_.FullName }
$sources += $moduleSources
$sources += Get-ChildItem -Path 'recomp/runtime' -Filter '*.c' | ForEach-Object { $_.FullName }
$duplicates = $sources | Group-Object { [IO.Path]::GetFileNameWithoutExtension($_) } | Where-Object Count -gt 1
if ($duplicates) { throw "object name collision: $($duplicates.Name -join ', ')" }

# Skip translation units whose object is newer than the source and the headers
# it depends on. Rebuilding all 70 units costs about eight minutes, most of it
# in a few very large shards, so fixing one shard should not pay for the rest.
# Runtime units depend on every runtime header. Generated shards depend on the
# headers that shape their code (recomp_runtime.h, x86_state.h); the generated
# prototype list is excluded because it changes on every lift and a shard that
# references a new function has itself changed.
function Get-NewestStamp($items) {
    ($items | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1).LastWriteTimeUtc
}
$runtimeDir = (Resolve-Path 'recomp/runtime').Path
$runtimeHeaders = Get-ChildItem -Path $runtimeDir -Filter '*.h'
$runtimeHeaderStamp = Get-NewestStamp $runtimeHeaders
$shardHeaderStamp = Get-NewestStamp ($runtimeHeaders | Where-Object { $_.Name -in @('recomp_runtime.h', 'x86_state.h') })
$flagsPath = Join-Path $Obj 'compile-flags.txt'
$flagsKey = (@((Resolve-Path $clang).Path, (Get-Item $clang).LastWriteTimeUtc.Ticks) + $flags) -join "`n"
$sameFlags = (Test-Path -LiteralPath $flagsPath) -and
    ([IO.File]::ReadAllText((Resolve-Path $flagsPath).Path) -ceq $flagsKey)
if (-not $sameFlags) {
    Write-Host "compiler/flags changed; rebuilding with $Opt"
    if (Test-Path -LiteralPath $flagsPath) { Remove-Item -LiteralPath $flagsPath }
}
$profileHeaderStamp = Get-NewestStamp ($runtimeHeaders | Where-Object Name -eq 'recomp_profile.h')
$videoHeaderStamp = Get-NewestStamp ($runtimeHeaders | Where-Object Name -eq 'game_video.h')
$touchHeaderStamp = Get-NewestStamp ($runtimeHeaders | Where-Object Name -eq 'game_touch.h')
$cameraHeaderStamp = Get-NewestStamp ($runtimeHeaders | Where-Object Name -eq 'game_camera.h')

$pending = @()
$objects = @()
$skipped = 0
foreach ($source in $sources) {
    $object = Join-Path $Obj ([IO.Path]::GetFileNameWithoutExtension($source) + '.o')
    $objects += '"' + $object.Replace('\', '/') + '"'
    $sourceItem = Get-Item $source
    $stamp = $sourceItem.LastWriteTimeUtc
    $headerStamp = if ($sourceItem.DirectoryName -eq $runtimeDir) { $runtimeHeaderStamp } else { $shardHeaderStamp }
    # Game/dispatch shards with platform hooks include these headers directly.
    if ($sourceItem.Name -eq 'recomp_dispatch.c' -and $profileHeaderStamp -gt $headerStamp) {
        $headerStamp = $profileHeaderStamp
    } elseif ($sourceItem.DirectoryName -eq (Resolve-Path $Src).Path -and $sourceItem.Name -like 'game_*.c') {
        if ($profileHeaderStamp -gt $headerStamp -or $videoHeaderStamp -gt $headerStamp -or
            $touchHeaderStamp -gt $headerStamp -or $cameraHeaderStamp -gt $headerStamp) {
            $includes = Get-Content -LiteralPath $source -TotalCount 7
            if ($includes -contains '#include "recomp_profile.h"' -and $profileHeaderStamp -gt $headerStamp) {
                $headerStamp = $profileHeaderStamp
            }
            if ($includes -contains '#include "game_video.h"' -and $videoHeaderStamp -gt $headerStamp) {
                $headerStamp = $videoHeaderStamp
            }
            if ($includes -contains '#include "game_touch.h"' -and $touchHeaderStamp -gt $headerStamp) {
                $headerStamp = $touchHeaderStamp
            }
            if ($includes -contains '#include "game_camera.h"' -and $cameraHeaderStamp -gt $headerStamp) {
                $headerStamp = $cameraHeaderStamp
            }
        }
    }
    if ($headerStamp -gt $stamp) { $stamp = $headerStamp }
    if (-not $Force -and $sameFlags -and (Test-Path $object) -and
        (Get-Item $object).LastWriteTimeUtc -gt $stamp) {
        $skipped++
        continue
    }
    $pending += $source
}
if ($skipped) { Write-Host "up to date: $skipped" }

Write-Host "compiling $($pending.Count) translation units with $Jobs jobs"
$sw = [Diagnostics.Stopwatch]::StartNew()

$results = $pending | ForEach-Object -ThrottleLimit $Jobs -Parallel {
    $source = $_
    $name = [IO.Path]::GetFileNameWithoutExtension($source)
    $object = Join-Path $using:Obj "$name.o"
    $output = & $using:clang @($using:flags) -c $source -o $object 2>&1
    [pscustomobject]@{
        Name   = $name
        Object = $object
        Code   = $LASTEXITCODE
        Output = ($output | Out-String)
    }
}

$sw.Stop()
$failed = $results | Where-Object Code -ne 0
foreach ($failure in $failed) {
    Write-Host "FAILED $($failure.Name)" -ForegroundColor Red
    Write-Host $failure.Output
}
Write-Host ("compiled {0}/{1} in {2:N1} s" -f (@($results).Count - @($failed).Count), @($results).Count, $sw.Elapsed.TotalSeconds)
if ($failed) { throw "$(@($failed).Count) translation units failed" }
[IO.File]::WriteAllText([IO.Path]::GetFullPath($flagsPath), $flagsKey)

$archiveRsp = Write-ResponseFile 'archive' $objects
$pendingArchive = "$Lib.pending"
if (Test-Path $pendingArchive) { Remove-Item -LiteralPath $pendingArchive }
& $ar rcs $pendingArchive $archiveRsp
if ($LASTEXITCODE -ne 0) { throw 'could not create the ARM64 archive' }
Move-Item -Force -LiteralPath $pendingArchive -Destination $Lib
Write-Host ("archive: {0}  ({1:N1} MB)" -f $Lib, ((Get-Item $Lib).Length / 1MB))
