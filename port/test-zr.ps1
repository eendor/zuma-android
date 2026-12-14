param([int]$Seconds=8,[switch]$Build,[switch]$ResetDisplay,[string]$Device=$env:ANDROID_SERIAL)
$ErrorActionPreference='Stop'
$d=if ($Device) { $Device } else { adb get-serialno }
$pkg='org.zuma.revenge.recomp'
if ($Build) { & "$PSScriptRoot\build.ps1" -Id zr -RuntimeOnly *> "$PSScriptRoot\work\zr\test.log" }
adb -s $d shell run-as $pkg test -f files/properties/resources.xml
if ($LASTEXITCODE) { throw 'Install the complete APK first' }
adb -s $d install -r "$PSScriptRoot\work\zr\runtime-test.apk"
if ($LASTEXITCODE) { throw 'Install failed' }
if ($ResetDisplay) { adb -s $d shell "run-as $pkg sed -i '/Test3D/d' files/registry.txt" }
$since=(adb -s $d shell 'date +%m-%d\ %H:%M:%S.000').Trim()
adb -s $d shell am start -W -n "$pkg/android.app.NativeActivity" | Select-String 'TotalTime'
Start-Sleep -Seconds $Seconds
adb -s $d logcat -d -T $since -v time -s zuma:I zvk:I ddraw:I recomp:I bass:I | Where-Object {$_ -notmatch 'unresolved import|Boot |bound |mapped at'} | Select-Object -Last 11 | ForEach-Object { $_.Substring(0,[Math]::Min(245,$_.Length)) }
