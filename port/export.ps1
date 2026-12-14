param([string]$Id = 'zd')
# IDA database -> JSON. Run once per change to the exporter, then lift.ps1.
# Addresses the translator reports outside every function accumulate in
# extra_functions.json: the database is not saved, so each export needs them all.
$env:PYTHONDONTWRITEBYTECODE = '1'
$work = "$PSScriptRoot\work\$Id"
if (-not (Test-Path "$work\Zuma.exe.i64")) { python -I "$PSScriptRoot\tools\ida_make_db.py" "$work\Zuma.exe" }
python -c @'
import json, sys, pathlib
work = pathlib.Path(sys.argv[1])
kept = work / 'extra_functions.json'
found = {'orphans': [], 'branch_orphans': []}
for path in (kept, work / 'entrypoints.json'):
    if path.is_file():
        data = json.loads(path.read_text())
        found['orphans'] += data.get('orphans', [])
        found['branch_orphans'] += data.get('branch_orphans', [])
found['orphans'] = sorted(set(found['orphans']))
found['branch_orphans'] = sorted(map(list, set(map(tuple, found['branch_orphans']))))
kept.write_text(json.dumps(found))
'@ $work
python "$PSScriptRoot\tools\recomp_export.py" "$work\Zuma.exe.i64" "$work\zuma.json" --pe "$work\Zuma.exe" --add-functions "$work\extra_functions.json"
