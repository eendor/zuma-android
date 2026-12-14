# Game executable -> C, from the IDA export. Run before build.ps1.
param([string]$Id = 'zd')
$ErrorActionPreference = 'Stop'
$env:PYTHONDONTWRITEBYTECODE = '1'
$work = "$PSScriptRoot\work\$Id"
python "$PSScriptRoot\recomp\gen_entrypoints.py" "$work\zuma.json" "$work\Zuma.exe" "$work\entrypoints.json"
if ($LASTEXITCODE) { exit 1 }
if (Test-Path "$work\src") { Remove-Item -Recurse -Force "$work\src" }
python "$PSScriptRoot\recomp\recompile.py" "$work\zuma.json" "$work\Zuma.exe" --entries "$work\entrypoints.json" --out "$work\src" --report "$work\coverage.json"
