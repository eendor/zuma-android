$ErrorActionPreference = 'Stop'
$module = "$PSScriptRoot\work\zr\modules\j2k-codec"
$image = "$module\image.json"
$dll = "$module\j2k-codec.dll"
python "$PSScriptRoot\recomp\gen_entrypoints.py" $image $dll "$module\entries.json"
if ($LASTEXITCODE) { throw 'codec entry point analysis failed' }
python "$PSScriptRoot\recomp\recompile.py" $image $dll --entries "$module\entries.json" --out "$module\src" --prefix j2k --report "$module\coverage.json"
if ($LASTEXITCODE) { throw 'codec translation failed' }
