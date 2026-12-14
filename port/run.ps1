# Build, install, launch and show the runtime's log.
param([string]$Device = $env:ANDROID_SERIAL, [int]$Wait = 12, [switch]$NoBuild,
    [ValidateSet('zd','zr')][string]$Id = 'zd', [switch]$InstallOnly)
$ErrorActionPreference = 'Stop'
if (!$Device) { $Device = adb get-serialno }
$apk = if ($Id -eq 'zr') { 'ZumasRevenge-arm64.apk' } else { 'ZumaDeluxe-arm64.apk' }
$package = if ($Id -eq 'zr') { 'org.zuma.revenge.recomp' } else { 'org.zuma.deluxe.recomp' }
if (-not $NoBuild) {
    & "$PSScriptRoot\build.ps1" -Id $Id *>&1 | Out-File "$PSScriptRoot\work\$Id\build.log"
    $log = (Get-Content "$PSScriptRoot\work\$Id\build.log") -replace '\x1b\[[0-9;]*m', ''
    $log | Select-String 'error:|^== |undefined symbol|built |Exception' | ForEach-Object Line | Select-Object -First 20
    if (-not ($log -match '^built ')) { exit 1 }
}
adb -s $Device install -r "$PSScriptRoot\$apk" | Select-Object -Last 1
if ($LASTEXITCODE) { throw 'APK installation failed' }
if ($InstallOnly) { return }
$since = (adb -s $Device shell 'date +%m-%d\ %H:%M:%S.000').Trim()
adb -s $Device shell am start -n "$package/android.app.NativeActivity" | Out-Null
Start-Sleep $Wait
adb -s $Device logcat -d -T $since -v brief | Select-String '\b(zuma|recomp|zvk|ddraw|bass)\b\s*\(|Fatal signal| #\d\d pc' |
    ForEach-Object { $_.Line -replace '/data/app/\S+/lib/arm64/', '' } |
    Where-Object { $_ -notmatch 'Boot ' } | Select-Object -Last 25
